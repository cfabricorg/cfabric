/* Self-contained x86-64 ELF object writer and multi-TU ELF linker.
 *
 * x86-64 object mode emits position-independent code with recorded object
 * references (a 7-byte RIP-relative LEA/MOV placeholder).  This module
 * snapshots one translation unit (or merges several), relocates those
 * references, serializes pointer initializers, and writes ELF32? no: ELF64
 * relocatable objects, executables and shared libraries in-process. */
#include "cfabric_ir.h"
#include "arch/object.h"
#include "frontend/frontend.h"
#include "util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define X64_ELF_BASE 0x400000ULL
#define X64_ELF_PAGE 0x1000u

typedef struct {
    uint32_t off;        /* code offset in merged code */
    uint8_t  space;      /* 0 code, 1 data, 2 string, 3 extern */
    uint8_t  is_var;
    uint32_t target;     /* resolved offset or import index */
    char    *name;
} X64Ref;

typedef struct {
    uint32_t off;        /* data offset in merged data */
    uint8_t  space;      /* 0 code, 1 data, 2 string, 3 extern */
    uint8_t  width;
    uint8_t  init_kind;
    uint8_t  is_var;
    uint32_t target;
    int64_t  addend;
    char    *name;
} X64Ptr;

typedef struct {
    char    *name;
    uint8_t  is_code, is_static, is_export;
    uint32_t offset;
} X64Sym;

typedef struct {
    uint8_t *code; uint32_t code_len, code_cap;
    uint8_t *data; uint32_t data_len, data_cap;
    uint8_t *str;  uint32_t str_len,  str_cap;
    X64Ref *refs; uint32_t nref, ref_cap;
    X64Ptr *ptr; uint32_t nptr, ptr_cap;
    X64Sym *sym; uint32_t nsym, sym_cap;
    uint32_t *inits; uint32_t ninits, init_cap;
    uint32_t main_off;
    bool has_main;
} X64Agg;

typedef struct { uint8_t *buf; uint32_t size, cap, cursor; X64Ptr *ptrs; uint32_t nptr, cap_ptr; } X64DataBuild;

static void *x64grow(void *p, uint32_t *cap, uint32_t need, size_t item) {
    if (need <= *cap) return p;
    uint32_t n = *cap ? *cap : 16;
    while (n < need) n *= 2;
    void *q = realloc(p, (size_t)n * item);
    if (!q) cf_die(0, "cannot allocate x86-64 object buffer");
    *cap = n;
    return q;
}
static uint32_t x64append(uint8_t **buf, uint32_t *len, uint32_t *cap,
                          const void *src, uint32_t n) {
    *buf = x64grow(*buf, cap, *len + n, 1);
    uint32_t at = *len;
    if (n) memcpy(*buf + at, src, n);
    *len += n;
    return at;
}
static uint32_t x64align(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }
static void x64put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void x64put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void x64put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static char *x64strdup(const char *s) {
    size_t n = strlen(s ? s : "") + 1;
    char *r = malloc(n);
    if (!r) cf_die(0, "out of memory");
    memcpy(r, s ? s : "", n);
    return r;
}

static void x64_need(X64DataBuild *d, uint32_t limit) {
    if (limit <= d->size) return;
    d->buf = realloc(d->buf, limit ? limit : 1);
    if (!d->buf) cf_die(0, "cannot allocate x86-64 data");
    memset(d->buf + d->size, 0, limit - d->size);
    d->size = limit;
}
static void x64d_begin(void *ctx, const GlobalVar *var, bool initialized) {
    X64DataBuild *d = ctx; (void)initialized;
    d->cursor = var->data_off;
    x64_need(d, d->cursor);
}
static void x64d_zeros(void *ctx, uint32_t count) {
    X64DataBuild *d = ctx; x64_need(d, d->cursor + count); d->cursor += count;
}
static void x64d_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    X64DataBuild *d = ctx; x64_need(d, d->cursor + count);
    if (bytes) memcpy(d->buf + d->cursor, bytes, count);
    d->cursor += count;
}
static void x64d_pointer(void *ctx, const GlobalInit *init) {
    X64DataBuild *d = ctx;
    uint32_t width = cf_mem_width(init->mem_kind);
    x64_need(d, d->cursor + width);
    d->ptrs = x64grow(d->ptrs, &d->cap_ptr, d->nptr + 1, sizeof(*d->ptrs));
    d->ptrs[d->nptr++] = (X64Ptr){d->cursor, 0, (uint8_t)width,
                                  (uint8_t)init->sym_kind, 0, init->sym_id,
                                  init->val, NULL};
    d->cursor += width;
}
static void x64d_static_bss(void *ctx, uint32_t size) { (void)ctx; (void)size; }
static const CfObjectGlobals x64_data_writer = {
    x64d_begin, x64d_zeros, x64d_bytes, x64d_pointer, NULL, x64d_static_bss
};

static const char *x64_extern_name(const ExternFn *ef) {
    return ef->asm_label ? g_cf.str_pool + ef->asm_label - 1 : ef->name;
}

static int x64_snapshot_unit(X64Agg *agg) {
    X64DataBuild xd = {0};
    x64_need(&xd, g_cf.data_used);
    if (!cf_object_write_globals(&xd, &x64_data_writer)) {
        free(xd.buf); free(xd.ptrs); return 1;
    }
    uint32_t code_base = x64append(&agg->code, &agg->code_len, &agg->code_cap,
                                   g_cf.jit_buf, g_cf.jit_len);
    uint32_t str_base = x64append(&agg->str, &agg->str_len, &agg->str_cap,
                                  g_cf.str_pool, g_cf.str_used);
    uint32_t data_base = x64append(&agg->data, &agg->data_len, &agg->data_cap,
                                   xd.buf, xd.size);

    for (size_t i = 0; i < cf_object_ref_count(); i++) {
        uint32_t off, target; enum CfObjectTarget kind; unsigned reg;
        cf_object_ref_get(i, &off, &kind, &target, &reg);
        (void)reg;
        X64Ref rec;
        memset(&rec, 0, sizeof(rec));
        rec.off = code_base + off;
        if (kind == CF_OBJ_TLS_GLOBAL || kind == CF_OBJ_TLS_EXTERN) {
            fprintf(stderr, "cfabric: TLS is not supported in self-contained x86-64 objects\n");
            free(xd.buf); free(xd.ptrs); return 1;
        }
        switch (kind) {
        case CF_OBJ_CORE:
            rec.space = 0;
            rec.target = code_base + g_cf.cores[target].jit_offset;
            break;
        case CF_OBJ_GLOBAL:
            rec.space = 1;
            rec.target = data_base + target;
            break;
        case CF_OBJ_STRING:
            rec.space = 2;
            rec.target = str_base + target;
            break;
        case CF_OBJ_EXTERN: {
            if (target >= g_cf.extern_count) { free(xd.buf); free(xd.ptrs); return 1; }
            const ExternFn *ef = &g_cf.externs[target];
            rec.space = 3;
            rec.name = x64strdup(x64_extern_name(ef));
            rec.is_var = ef->is_var ? 1 : 0;
            break;
        }
        default: free(xd.buf); free(xd.ptrs); return 1;
        }
        agg->refs = x64grow(agg->refs, &agg->ref_cap, agg->nref + 1, sizeof(*agg->refs));
        agg->refs[agg->nref++] = rec;
    }

    for (uint32_t i = 0; i < xd.nptr; i++) {
        X64Ptr rec = xd.ptrs[i];
        rec.off += data_base;
        switch (rec.init_kind) {
        case INIT_CORE:
            rec.space = 0;
            rec.target = code_base + g_cf.cores[rec.target].jit_offset;
            break;
        case INIT_GLOBAL: {
            uint32_t id = cf_global_definition(rec.target);
            rec.space = 1;
            rec.target = data_base + g_cf.globals[id].data_off;
            break;
        }
        case INIT_LABEL:
            rec.space = 0;
            rec.target = code_base + cf_x64_label_offset(rec.target);
            break;
        case INIT_STRING:
            rec.space = 2;
            rec.target = str_base + (uint32_t)rec.addend;
            rec.addend = 0;
            break;
        case INIT_EXTERN: {
            if (rec.target >= g_cf.extern_count) { free(xd.buf); free(xd.ptrs); return 1; }
            const ExternFn *ef = &g_cf.externs[rec.target];
            rec.space = 3;
            rec.name = x64strdup(x64_extern_name(ef));
            rec.is_var = ef->is_var ? 1 : 0;
            break;
        }
        default: break;
        }
        agg->ptr = x64grow(agg->ptr, &agg->ptr_cap, agg->nptr + 1, sizeof(*agg->ptr));
        agg->ptr[agg->nptr++] = rec;
    }
    free(xd.buf); free(xd.ptrs);

    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (!core->is_defined || !cf_core_has_body(core)) continue;
        X64Sym s;
        memset(&s, 0, sizeof(s));
        if (core->is_static) {
            char local[48];
            snprintf(local, sizeof(local), "cf.local.fn.%u", i);
            s.name = x64strdup(local);
        } else s.name = x64strdup(core->name);
        s.is_code = 1;
        s.is_static = core->is_static ? 1 : 0;
        s.is_export = (!core->is_static && !strstr(s.name, "__cf_")) ? 1 : 0;
        s.offset = code_base + core->jit_offset;
        agg->sym = x64grow(agg->sym, &agg->sym_cap, agg->nsym + 1, sizeof(*agg->sym));
        agg->sym[agg->nsym++] = s;
        if ((int)g_cf.main_core_id == (int)i) {
            agg->main_off = s.offset;
            agg->has_main = true;
        }
        if ((int)g_cf.init_core_id == (int)i) {
            agg->inits = x64grow(agg->inits, &agg->init_cap, agg->ninits + 1, sizeof(*agg->inits));
            agg->inits[agg->ninits++] = s.offset;
        }
    }
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        const GlobalVar *var = &g_cf.globals[i];
        if (var->replacement) continue;
        X64Sym s;
        memset(&s, 0, sizeof(s));
        if (var->is_static) {
            char local[48];
            snprintf(local, sizeof(local), "cf.local.data.%u", i);
            s.name = x64strdup(local);
        } else s.name = x64strdup(var->name);
        s.is_static = var->is_static ? 1 : 0;
        s.is_export = (!var->is_static && !strstr(s.name, "__cf_")) ? 1 : 0;
        s.offset = data_base + var->data_off;
        agg->sym = x64grow(agg->sym, &agg->sym_cap, agg->nsym + 1, sizeof(*agg->sym));
        agg->sym[agg->nsym++] = s;
    }
    return 0;
}

static int x64_lookup(const X64Agg *agg, const char *name) {
    for (uint32_t i = 0; i < agg->nsym; i++)
        if (!agg->sym[i].is_static && !strcmp(agg->sym[i].name, name)) return (int)i;
    return -1;
}

static void x64_free_agg(X64Agg *agg) {
    free(agg->code); free(agg->data); free(agg->str);
    for (uint32_t i = 0; i < agg->nref; i++) free(agg->refs[i].name);
    for (uint32_t i = 0; i < agg->nptr; i++) free(agg->ptr[i].name);
    for (uint32_t i = 0; i < agg->nsym; i++) free(agg->sym[i].name);
    free(agg->refs); free(agg->ptr); free(agg->sym); free(agg->inits);
    memset(agg, 0, sizeof(*agg));
}

/* --- Dynamic ELF image (ET_EXEC and ET_DYN) ------------------------------ */
typedef struct { char name[CF_IDENT_SIZE]; uint32_t got_off; } X64Import;
typedef struct { char name[CF_IDENT_SIZE]; uint8_t is_code; uint32_t offset; uint32_t sym; } X64Export;

static int x64_imp_find(const X64Import *im, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(im[i].name, name)) return (int)i;
    return -1;
}
static int x64_def_cmp(const void *a, const void *b) {
    return strcmp(((const X64Export *)a)->name, ((const X64Export *)b)->name);
}

static int x64_elf_image(X64Agg *agg, const char *path, bool shared, const char *soname) {
    if (!shared && !agg->has_main) {
        fprintf(stderr, "cfabric: --exe requires main()\n");
        return 1;
    }
    X64Import *imports = calloc(512, sizeof(*imports));
    uint32_t nimports = 0;
    X64Export *exports = calloc((agg->nsym ? agg->nsym : 1) + 1, sizeof(*exports));
    uint32_t nexports = 0;
    if (!imports || !exports) cf_die(0, "out of memory");

    /* Resolve code references and pointer initializers. */
    for (uint32_t i = 0; i < agg->nref; i++) {
        X64Ref *r = &agg->refs[i];
        if (r->space != 3) continue;
        int sid = x64_lookup(agg, r->name);
        if (sid >= 0) {
            r->space = agg->sym[sid].is_code ? 0 : 1;
            r->target = agg->sym[sid].offset;
        } else {
            char base[CF_IDENT_SIZE];
            snprintf(base, sizeof(base), "%s", r->name);
            const char *nm = base[0] == '_' && base[1] ? base + 1 : base;
            int idx = x64_imp_find(imports, nimports, nm);
            if (idx < 0) {
                if (nimports >= 512) cf_die(0, "too many x86-64 ELF imports");
                idx = (int)nimports++;
                snprintf(imports[idx].name, sizeof(imports[idx].name), "%s", nm);
            }
            r->target = (uint32_t)idx;
        }
    }
    for (uint32_t i = 0; i < agg->nptr; i++) {
        X64Ptr *p = &agg->ptr[i];
        if (p->space != 3) continue;
        int sid = x64_lookup(agg, p->name);
        if (sid >= 0) {
            p->space = agg->sym[sid].is_code ? 0 : 1;
            p->target = agg->sym[sid].offset;
        } else {
            fprintf(stderr, "cfabric: imported data pointer '%s' is not supported in x86-64 ELF\n",
                    p->name);
            return 1;
        }
    }
    bool freebsd_entry = !shared && g_cf.target_os == CF_OS_FREEBSD;
    bool netbsd_entry = !shared && g_cf.target_os == CF_OS_NETBSD;
    bool openbsd_entry = !shared && g_cf.target_os == CF_OS_OPENBSD;
    bool dragonfly_entry = !shared && g_cf.target_os == CF_OS_DRAGONFLY;
    const char *entry_import = freebsd_entry ? "__libc_start1" :
                               netbsd_entry ? "_libc_init" :
                               openbsd_entry ? "_csu_finish" :
                               dragonfly_entry ? "_init_tls" :
                               (cf_elf_direct_entry() ? "exit" : "__libc_start_main");
    int start_idx = -1;
    if (!shared) {
        start_idx = x64_imp_find(imports, nimports, entry_import);
        if (start_idx < 0) {
            if (nimports >= 512) cf_die(0, "too many x86-64 ELF imports");
            start_idx = (int)nimports++;
            snprintf(imports[start_idx].name, sizeof(imports[start_idx].name), "%s", entry_import);
        }
        if ((netbsd_entry || openbsd_entry) && x64_imp_find(imports, nimports, "exit") < 0) {
            if (nimports >= 512) cf_die(0, "too many x86-64 ELF imports");
            snprintf(imports[nimports++].name, CF_IDENT_SIZE, "%s", "exit");
        }
        if (dragonfly_entry) {
            static const char *const dfimp[] = {"_rtld_call_init", "atexit", "exit"};
            for (unsigned di = 0; di < 3; di++) {
                if (x64_imp_find(imports, nimports, dfimp[di]) >= 0) continue;
                if (nimports >= 512) cf_die(0, "too many x86-64 ELF imports");
                snprintf(imports[nimports++].name, CF_IDENT_SIZE, "%s", dfimp[di]);
            }
        }
    }
    if (shared) {
        for (uint32_t i = 0; i < agg->nsym; i++) {
            if (!agg->sym[i].is_export || agg->sym[i].is_static) continue;
            if (!strncmp(agg->sym[i].name, "cf.", 3) || !strncmp(agg->sym[i].name, ".L", 2)) continue;
            bool dup = false;
            for (uint32_t j = 0; j < nexports; j++)
                if (!strcmp(exports[j].name, agg->sym[i].name)) dup = true;
            if (dup) continue;
            snprintf(exports[nexports].name, sizeof(exports[nexports].name), "%s", agg->sym[i].name);
            exports[nexports].is_code = agg->sym[i].is_code;
            exports[nexports].offset = agg->sym[i].offset;
            nexports++;
        }
        qsort(exports, nexports, sizeof(*exports), x64_def_cmp);
    }

    const char *libc_name = cf_elf_libc_soname();
    const char *soname_s = soname && *soname ? soname : "libcfabric.so";
    const char *interp_path = cf_elf_interp_path();
    uint32_t interp_size = shared ? 0 : (uint32_t)strlen(interp_path) + 1;
    
    uint32_t entry_size = shared ? 0u : 192u;
    uint32_t entry_rel = x64align(agg->code_len, 16u);
    uint32_t text_size = x64align(entry_rel + entry_size, 16u);
    uint32_t note_size = shared ? 0u : (freebsd_entry ? 72u :
                                        ((netbsd_entry || openbsd_entry) ? 24u :
                                         (dragonfly_entry ? 28u : 0u)));
    uint32_t phnum = shared ? 4u : (note_size ? 7u : 6u);
    uint32_t hdr_size = 64u + phnum * 56u;
    uint32_t interp_off = hdr_size;
    uint32_t note_off = x64align(interp_off + interp_size, 4);
    uint32_t text_off = shared ? x64align(hdr_size, 16)
                               : x64align(note_off + note_size, 16);
    uint64_t base = shared ? 0 : X64_ELF_BASE;
    uint64_t text_va = base + text_off;
    uint64_t entry_va = text_va + entry_rel;
    uint32_t const_off = x64align(text_off + text_size, 16);
    uint64_t const_va = base + const_off;
    uint32_t const_size = agg->str_len;

    uint32_t nvars = freebsd_entry ? 2u :
                     (netbsd_entry ? 3u : (dragonfly_entry ? 2u : 0u));
    const char *var_names[3] = {"environ", "__progname", "__ps_strings"};
    uint32_t var_name_off[3] = {0, 0, 0};
    /* Dynamic string table. */
    size_t dynstr_cap = 96 + (size_t)(nimports + nexports) * (CF_IDENT_SIZE + 8);
    uint8_t *dynstr = calloc(1, dynstr_cap);
    uint32_t *imp_name_off = calloc(nimports ? nimports : 1, sizeof(*imp_name_off));
    uint32_t *exp_name_off = calloc(nexports ? nexports : 1, sizeof(*exp_name_off));
    if (!dynstr || !imp_name_off || !exp_name_off) cf_die(0, "out of memory");
    uint32_t dynstr_len = 1;
    uint32_t needed_off = dynstr_len;
    size_t ln = strlen(libc_name) + 1;
    memcpy(dynstr + dynstr_len, libc_name, ln); dynstr_len += (uint32_t)ln;
    uint32_t soname_off = 0;
    if (shared) {
        soname_off = dynstr_len;
        size_t sn = strlen(soname_s) + 1;
        memcpy(dynstr + dynstr_len, soname_s, sn); dynstr_len += (uint32_t)sn;
    }
    for (uint32_t i = 0; i < nimports; i++) {
        imp_name_off[i] = dynstr_len;
        size_t n = strlen(imports[i].name) + 1;
        memcpy(dynstr + dynstr_len, imports[i].name, n);
        dynstr_len += (uint32_t)n;
    }
    for (uint32_t i = 0; i < nexports; i++) {
        exp_name_off[i] = dynstr_len;
        size_t n = strlen(exports[i].name) + 1;
        memcpy(dynstr + dynstr_len, exports[i].name, n);
        dynstr_len += (uint32_t)n;
    }
    for (uint32_t i = 0; i < nvars; i++) {
        var_name_off[i] = dynstr_len;
        size_t n = strlen(var_names[i]) + 1;
        memcpy(dynstr + dynstr_len, var_names[i], n);
        dynstr_len += (uint32_t)n;
    }
    if (dynstr_len > dynstr_cap) cf_die(0, "ELF string table overflow");
    uint32_t dynstr_off = x64align(const_off + const_size, 8);
    uint32_t dynsym_off = x64align(dynstr_off + dynstr_len, 8);
    uint32_t nsyms = 1 + nimports + nexports + nvars;
    uint32_t dynsym_size = nsyms * 24u;
    uint32_t nbucket = (nimports + nexports + nvars) ? nimports + nexports + nvars : 1u;
    uint32_t hash_off = x64align(dynsym_off + dynsym_size, 8);
    uint32_t hash_size = 8u + nbucket * 4u + nsyms * 4u;
    uint32_t rela_off = x64align(hash_off + hash_size, 8);
    uint32_t nrelative = shared ? agg->nptr : 0;
    uint32_t rela_count = nimports + nrelative;
    uint32_t rela_size = rela_count * 24u;
    uint32_t rx_end = x64align(rela_off + rela_size, 16);

    uint32_t data_off_file = x64align(rx_end, X64_ELF_PAGE);
    uint32_t got_off = x64align(agg->data_len, 8);
    uint32_t got_size = nimports * 8u;
    for (uint32_t i = 0; i < nimports; i++) imports[i].got_off = i * 8u;
    uint32_t exvars_off = x64align(got_off + got_size, 8);
    uint32_t dynamic_rel = x64align(exvars_off + nvars * 8u, 8);
    unsigned ndyn = shared ? 11u : 10u;
    uint32_t dynamic_size = ndyn * 16u;
    uint32_t rw_file_size = dynamic_rel + dynamic_size;
    uint32_t rw_memsz = x64align(rw_file_size, X64_ELF_PAGE);
    uint64_t rw_va = base + data_off_file;
    uint64_t data_va = rw_va;
    uint64_t got_va = rw_va + got_off;
    uint64_t exvars_va = rw_va + exvars_off;
    uint64_t dynamic_va = rw_va + dynamic_rel;
    uint64_t dynstr_va = base + dynstr_off;
    uint64_t dynsym_va = base + dynsym_off;
    uint64_t hash_va = base + hash_off;
    uint64_t rela_va = base + rela_off;
    uint64_t file_size = (uint64_t)data_off_file + rw_file_size;

    uint8_t *file = calloc((size_t)file_size, 1);
    if (!file) cf_die(0, "cannot allocate x86-64 ELF image");
    if (interp_size) memcpy(file + interp_off, interp_path, interp_size);
    if (freebsd_entry) {
        static const uint32_t note_types[3] = {1u, 4u, 2u};
        static const uint32_t note_descs[3] = {1405000u, 0u, 0u};
        for (unsigned ni = 0; ni < 3; ni++) {
            uint8_t *nt = file + note_off + ni * 24u;
            x64put32(nt + 0, 8u);
            x64put32(nt + 4, 4u);
            x64put32(nt + 8, note_types[ni]);
            memcpy(nt + 12, "FreeBSD", 8);
            x64put32(nt + 20, note_descs[ni]);
        }
    } else if (netbsd_entry) {
        uint8_t *nt = file + note_off;
        x64put32(nt + 0, 7u);
        x64put32(nt + 4, 4u);
        x64put32(nt + 8, 1u);
        memcpy(nt + 12, "NetBSD", 7);
        x64put32(nt + 20, 1002000000u);
    } else if (openbsd_entry) {
        uint8_t *nt = file + note_off;
        x64put32(nt + 0, 8u);
        x64put32(nt + 4, 4u);
        x64put32(nt + 8, 1u);
        memcpy(nt + 12, "OpenBSD", 8);
        x64put32(nt + 20, 0u);
    } else if (dragonfly_entry) {
        uint8_t *nt = file + note_off;
        x64put32(nt + 0, 10u);
        x64put32(nt + 4, 4u);
        x64put32(nt + 8, 1u);
        memcpy(nt + 12, "DragonFly", 10);
        x64put32(nt + 24, 600402u);
    }
    if (agg->code_len) memcpy(file + text_off, agg->code, agg->code_len);
    if (const_size) memcpy(file + const_off, agg->str, const_size);
    if (agg->data_len) memcpy(file + data_off_file, agg->data, agg->data_len);
    memcpy(file + dynstr_off, dynstr, dynstr_len);
    for (uint32_t i = 0; i < nvars; i++) {
        uint64_t initv = (i == 1u) ? dynstr_va : 0u;
        x64put64(file + data_off_file + exvars_off + i * 8u, initv);
    }

    /* Patch object-mode RIP-relative placeholders. */
    for (uint32_t i = 0; i < agg->nref; i++) {
        X64Ref *r = &agg->refs[i];
        if (r->off + 7 > agg->code_len) continue;
        uint64_t target_va;
        bool got = false;
        if (r->space == 0) target_va = text_va + r->target;
        else if (r->space == 1) target_va = data_va + r->target;
        else if (r->space == 2) target_va = const_va + r->target;
        else {
            if (r->target >= nimports) return 1;
            target_va = got_va + imports[r->target].got_off;
            got = true;
        }
        uint8_t *loc = file + text_off + r->off;
        loc[1] = got ? 0x8BU : 0x8DU;
        int64_t disp = (int64_t)target_va - (int64_t)(text_va + r->off + 7u);
        x64put32(loc + 3, (uint32_t)(int32_t)disp);
    }

    /* Data pointer initializers. */
    for (uint32_t i = 0; i < agg->nptr; i++) {
        X64Ptr *p = &agg->ptr[i];
        uint64_t target_va;
        if (p->space == 0) target_va = text_va + p->target;
        else if (p->space == 1) target_va = data_va + p->target;
        else if (p->space == 2) target_va = const_va + p->target;
        else { target_va = 0; }
        uint64_t val = target_va + (uint64_t)p->addend;
        if (p->off + p->width > agg->data_len) return 1;
        if (shared) memset(file + data_off_file + p->off, 0, p->width);
        else if (p->width == 8) x64put64(file + data_off_file + p->off, val);
        else x64put32(file + data_off_file + p->off, (uint32_t)val);
    }

    /* Entry stub. */
    if (!shared) {
        uint8_t *e = file + text_off + entry_rel;
        uint32_t w = 0;
        uint64_t main_va = text_va + agg->main_off;
        if (freebsd_entry) {
            /* FreeBSD entry ABI: rdi = char **ap, rsi = cleanup hook.
             * __libc_start1(argc, argv, envp, cleanup, main) initializes
             * environ/progname/TLS and calls main. */
            e[w++] = 0x48; e[w++] = 0x83; e[w++] = 0xE4; e[w++] = 0xF0; /* and rsp,-16 */
            if (agg->ninits) {
                e[w++] = 0x57;               /* push rdi (ap) */
                e[w++] = 0x56;               /* push rsi (cleanup) */
                for (uint32_t i = 0; i < agg->ninits; i++) {
                    uint64_t target = text_va + agg->inits[i];
                    e[w++] = 0xE8;
                    x64put32(e + w, (uint32_t)(int64_t)(target - (entry_va + w + 4u)));
                    w += 4;
                }
                e[w++] = 0x5E;               /* pop rsi */
                e[w++] = 0x5F;               /* pop rdi */
            }
            e[w++] = 0x49; e[w++] = 0x89; e[w++] = 0xF1; /* mov r9,rsi (cleanup) */
            e[w++] = 0x48; e[w++] = 0x89; e[w++] = 0xF8; /* mov rax,rdi (ap) */
            e[w++] = 0x4C; e[w++] = 0x63; e[w++] = 0x10; /* movsxd r10,dword [rax] */
            e[w++] = 0x48; e[w++] = 0x8D; e[w++] = 0x70; e[w++] = 0x08; /* lea rsi,[rax+8] */
            e[w++] = 0x4A; e[w++] = 0x8D; e[w++] = 0x54; e[w++] = 0xD0; e[w++] = 0x10; /* lea rdx,[rax+r10*8+16] */
            e[w++] = 0x44; e[w++] = 0x89; e[w++] = 0xD7; /* mov edi,r10d */
            e[w++] = 0x4C; e[w++] = 0x89; e[w++] = 0xC9; /* mov rcx,r9 */
            e[w++] = 0x49; e[w++] = 0xB8; x64put64(e + w, main_va); w += 8;
            uint64_t slot_va = got_va + imports[start_idx].got_off;
            uint32_t disp = (uint32_t)(slot_va - (entry_va + w + 6u));
            e[w++] = 0xFF; e[w++] = 0x15; x64put32(e + w, disp); w += 4;
            e[w++] = 0xCC;
        } else if (netbsd_entry) {
            e[w++] = 0x48; e[w++] = 0x83; e[w++] = 0xE4; e[w++] = 0xF0; /* and rsp,-16 */
            if (agg->ninits) {
                e[w++] = 0x53; /* push rbx (ps_strings) */
                e[w++] = 0x52; /* push rdx (cleanup) */
                for (uint32_t i = 0; i < agg->ninits; i++) {
                    uint64_t target = text_va + agg->inits[i];
                    e[w++] = 0xE8;
                    x64put32(e + w, (uint32_t)(int64_t)(target - (entry_va + w + 4u)));
                    w += 4;
                }
                e[w++] = 0x5A; /* pop rdx */
                e[w++] = 0x5B; /* pop rbx */
            }
            e[w++] = 0x49; e[w++] = 0x89; e[w++] = 0xDC; /* mov r12,rbx */
            e[w++] = 0x4C; e[w++] = 0x8B; e[w++] = 0x2B; /* mov r13,[rbx] */
            e[w++] = 0x44; e[w++] = 0x8B; e[w++] = 0x73; e[w++] = 0x08; /* mov r14d,[rbx+8] */
            e[w++] = 0x48; e[w++] = 0x8B; e[w++] = 0x43; e[w++] = 0x10; /* mov rax,[rbx+16] */
            e[w++] = 0x49; e[w++] = 0x89; e[w++] = 0xC7; /* mov r15,rax */
            e[w++] = 0x49; e[w++] = 0xBB; x64put64(e + w, exvars_va); w += 8;
            e[w++] = 0x49; e[w++] = 0x89; e[w++] = 0x03; /* mov [environ],rax */
            e[w++] = 0x49; e[w++] = 0xBB; x64put64(e + w, exvars_va + 16u); w += 8;
            e[w++] = 0x49; e[w++] = 0x89; e[w++] = 0x1B; /* mov [__ps_strings],rbx */
            e[w++] = 0x49; e[w++] = 0x8B; e[w++] = 0x45; e[w++] = 0x00; /* mov rax,[r13] */
            e[w++] = 0x48; e[w++] = 0x85; e[w++] = 0xC0; /* test rax,rax */
            uint32_t jnz_at = w;
            e[w++] = 0x75; e[w++] = 0x00;
            e[w++] = 0x48; e[w++] = 0xB8; x64put64(e + w, dynstr_va); w += 8;
            e[jnz_at + 1] = (uint8_t)(w - (jnz_at + 2u));
            e[w++] = 0x49; e[w++] = 0xBB; x64put64(e + w, exvars_va + 8u); w += 8;
            e[w++] = 0x49; e[w++] = 0x89; e[w++] = 0x03; /* mov [__progname],rax */
            uint64_t init_slot = got_va + imports[start_idx].got_off;
            uint32_t disp = (uint32_t)(init_slot - (entry_va + w + 6u));
            e[w++] = 0xFF; e[w++] = 0x15; x64put32(e + w, disp); w += 4;
            e[w++] = 0x44; e[w++] = 0x89; e[w++] = 0xF7; /* mov edi,r14d */
            e[w++] = 0x4C; e[w++] = 0x89; e[w++] = 0xEE; /* mov rsi,r13 */
            e[w++] = 0x4C; e[w++] = 0x89; e[w++] = 0xFA; /* mov rdx,r15 */
            e[w++] = 0x49; e[w++] = 0xB8; x64put64(e + w, main_va); w += 8;
            e[w++] = 0x41; e[w++] = 0xFF; e[w++] = 0xD0; /* call r8 */
            e[w++] = 0x89; e[w++] = 0xC7; /* mov edi,eax */
            int exit_idx = x64_imp_find(imports, nimports, "exit");
            uint64_t exit_slot = got_va + imports[exit_idx].got_off;
            disp = (uint32_t)(exit_slot - (entry_va + w + 6u));
            e[w++] = 0xFF; e[w++] = 0x15; x64put32(e + w, disp); w += 4;
            e[w++] = 0x0F; e[w++] = 0x0B;
        } else if (openbsd_entry) {
            e[w++] = 0x49; e[w++] = 0x89; e[w++] = 0xE4; /* mov r12,rsp */
            e[w++] = 0x48; e[w++] = 0x83; e[w++] = 0xE4; e[w++] = 0xF0; /* and rsp,-16 */
            e[w++] = 0x41; e[w++] = 0x54; /* push r12 */
            e[w++] = 0x52; /* push rdx */
            if (agg->ninits) {
                for (uint32_t i = 0; i < agg->ninits; i++) {
                    uint64_t target = text_va + agg->inits[i];
                    e[w++] = 0xE8;
                    x64put32(e + w, (uint32_t)(int64_t)(target - (entry_va + w + 4u)));
                    w += 4;
                }
            }
            e[w++] = 0x5A; /* pop rdx */
            e[w++] = 0x41; e[w++] = 0x5C; /* pop r12 */
            e[w++] = 0x45; e[w++] = 0x8B; e[w++] = 0x2C; e[w++] = 0x24; /* mov r13d,[r12] */
            e[w++] = 0x4D; e[w++] = 0x8D; e[w++] = 0x74; e[w++] = 0x24; e[w++] = 0x08; /* lea r14,[r12+8] */
            e[w++] = 0x4F; e[w++] = 0x8D; e[w++] = 0x7C; e[w++] = 0xEC; e[w++] = 0x10; /* lea r15,[r12+r13*8+16] */
            e[w++] = 0x48; e[w++] = 0x89; e[w++] = 0xD3; /* mov rbx,rdx */
            e[w++] = 0x4C; e[w++] = 0x89; e[w++] = 0xF7; /* mov rdi,r14 */
            e[w++] = 0x4C; e[w++] = 0x89; e[w++] = 0xFE; /* mov rsi,r15 */
            e[w++] = 0x48; e[w++] = 0x89; e[w++] = 0xDA; /* mov rdx,rbx */
            uint64_t csu_slot = got_va + imports[start_idx].got_off;
            uint32_t disp = (uint32_t)(csu_slot - (entry_va + w + 6u));
            e[w++] = 0xFF; e[w++] = 0x15; x64put32(e + w, disp); w += 4;
            e[w++] = 0x48; e[w++] = 0x8B; e[w++] = 0x10; /* mov rdx,[rax] */
            e[w++] = 0x44; e[w++] = 0x89; e[w++] = 0xEF; /* mov edi,r13d */
            e[w++] = 0x4C; e[w++] = 0x89; e[w++] = 0xF6; /* mov rsi,r14 */
            e[w++] = 0x49; e[w++] = 0xB8; x64put64(e + w, main_va); w += 8;
            e[w++] = 0x41; e[w++] = 0xFF; e[w++] = 0xD0; /* call r8 */
            e[w++] = 0x89; e[w++] = 0xC7; /* mov edi,eax */
            int exit_idx = x64_imp_find(imports, nimports, "exit");
            uint64_t exit_slot = got_va + imports[exit_idx].got_off;
            disp = (uint32_t)(exit_slot - (entry_va + w + 6u));
            e[w++] = 0xFF; e[w++] = 0x15; x64put32(e + w, disp); w += 4;
            e[w++] = 0x0F; e[w++] = 0x0B;
        } else if (dragonfly_entry) {
            e[w++] = 0x48; e[w++] = 0x83; e[w++] = 0xE4; e[w++] = 0xF0; /* and rsp,-16 */
            e[w++] = 0x57; /* push rdi (ap) */
            e[w++] = 0x56; /* push rsi (cleanup) */
            int init_tls_idx = x64_imp_find(imports, nimports, "_init_tls");
            uint64_t slot = got_va + imports[init_tls_idx].got_off;
            uint32_t disp = (uint32_t)(slot - (entry_va + w + 6u));
            e[w++] = 0xFF; e[w++] = 0x15; x64put32(e + w, disp); w += 4;
            int rtld_idx = x64_imp_find(imports, nimports, "_rtld_call_init");
            slot = got_va + imports[rtld_idx].got_off;
            disp = (uint32_t)(slot - (entry_va + w + 6u));
            e[w++] = 0xFF; e[w++] = 0x15; x64put32(e + w, disp); w += 4;
            if (agg->ninits) {
                for (uint32_t i = 0; i < agg->ninits; i++) {
                    uint64_t target = text_va + agg->inits[i];
                    e[w++] = 0xE8;
                    x64put32(e + w, (uint32_t)(int64_t)(target - (entry_va + w + 4u)));
                    w += 4;
                }
            }
            e[w++] = 0x5E; /* pop rsi */
            e[w++] = 0x5F; /* pop rdi */
            e[w++] = 0x48; e[w++] = 0x89; e[w++] = 0xF3; /* mov rbx,rsi */
            e[w++] = 0x48; e[w++] = 0x89; e[w++] = 0xF8; /* mov rax,rdi */
            e[w++] = 0x4C; e[w++] = 0x63; e[w++] = 0x20; /* movsxd r12,dword [rax] */
            e[w++] = 0x4C; e[w++] = 0x8D; e[w++] = 0x68; e[w++] = 0x08; /* lea r13,[rax+8] */
            e[w++] = 0x4A; e[w++] = 0x8D; e[w++] = 0x74; e[w++] = 0xE0; e[w++] = 0x10; /* lea r14,[rax+r12*8+16] */
            e[w++] = 0x48; e[w++] = 0x89; e[w++] = 0xDF; /* mov rdi,rbx */
            int atx_idx = x64_imp_find(imports, nimports, "atexit");
            slot = got_va + imports[atx_idx].got_off;
            disp = (uint32_t)(slot - (entry_va + w + 6u));
            e[w++] = 0xFF; e[w++] = 0x15; x64put32(e + w, disp); w += 4;
            e[w++] = 0x44; e[w++] = 0x89; e[w++] = 0xE7; /* mov edi,r12d */
            e[w++] = 0x4C; e[w++] = 0x89; e[w++] = 0xEE; /* mov rsi,r13 */
            e[w++] = 0x4C; e[w++] = 0x89; e[w++] = 0xF2; /* mov rdx,r14 */
            e[w++] = 0x49; e[w++] = 0xB8; x64put64(e + w, main_va); w += 8;
            e[w++] = 0x41; e[w++] = 0xFF; e[w++] = 0xD0; /* call r8 */
            e[w++] = 0x89; e[w++] = 0xC7; /* mov edi,eax */
            int exit_idx = x64_imp_find(imports, nimports, "exit");
            slot = got_va + imports[exit_idx].got_off;
            disp = (uint32_t)(slot - (entry_va + w + 6u));
            e[w++] = 0xFF; e[w++] = 0x15; x64put32(e + w, disp); w += 4;
            e[w++] = 0x0F; e[w++] = 0x0B;
        } else if (cf_elf_direct_entry()) {
            for (uint32_t i = 0; i < agg->ninits; i++) {
                uint64_t target = text_va + agg->inits[i];
                e[w++] = 0xE8;
                x64put32(e + w, (uint32_t)(int64_t)(target - (entry_va + w + 4u)));
                w += 4;
            }
            e[w++] = 0x48; e[w++] = 0x8B; e[w++] = 0x3C; e[w++] = 0x24; /* mov rdi,[rsp] */
            e[w++] = 0x48; e[w++] = 0x8D; e[w++] = 0x74; e[w++] = 0x24; e[w++] = 0x08;
            e[w++] = 0x48; e[w++] = 0x89; e[w++] = 0xF8; /* mov rax,rdi */
            e[w++] = 0x48; e[w++] = 0x8D; e[w++] = 0x54; e[w++] = 0xC6; e[w++] = 0x08;
            e[w++] = 0x48; e[w++] = 0x83; e[w++] = 0xE4; e[w++] = 0xF0; /* and rsp,-16 */
            e[w++] = 0xE8;
            x64put32(e + w, (uint32_t)(int64_t)(main_va - (entry_va + w + 4u)));
            w += 4;
            e[w++] = 0x89; e[w++] = 0xC7; /* mov edi,eax */
            uint64_t slot_va = got_va + imports[start_idx].got_off;
            uint32_t disp = (uint32_t)(slot_va - (entry_va + w + 6u));
            e[w++] = 0xFF; e[w++] = 0x15; x64put32(e + w, disp); w += 4;
            e[w++] = 0x0F; e[w++] = 0x0B;
        } else {
            for (uint32_t i = 0; i < agg->ninits; i++) {
                uint64_t target = text_va + agg->inits[i];
                e[w++] = 0xE8;
                x64put32(e + w, (uint32_t)(int64_t)(target - (entry_va + w + 4u)));
                w += 4;
            }
            e[w++] = 0x48; e[w++] = 0x8B; e[w++] = 0x34; e[w++] = 0x24; /* mov rsi,[rsp] */
            e[w++] = 0x48; e[w++] = 0x8D; e[w++] = 0x54; e[w++] = 0x24; e[w++] = 0x08;
            e[w++] = 0x48; e[w++] = 0x89; e[w++] = 0xE0; /* mov rax,rsp */
            e[w++] = 0x48; e[w++] = 0x83; e[w++] = 0xE4; e[w++] = 0xF0; /* and rsp,-16 */
            e[w++] = 0x48; e[w++] = 0x83; e[w++] = 0xEC; e[w++] = 0x10;
            e[w++] = 0x48; e[w++] = 0x89; e[w++] = 0x04; e[w++] = 0x24;
            e[w++] = 0x48; e[w++] = 0xBF; x64put64(e + w, main_va); w += 8;
            e[w++] = 0x31; e[w++] = 0xC9; /* xor ecx,ecx */
            e[w++] = 0x45; e[w++] = 0x31; e[w++] = 0xC0;
            e[w++] = 0x45; e[w++] = 0x31; e[w++] = 0xC9;
            uint64_t slot_va = got_va + imports[start_idx].got_off;
            uint32_t disp = (uint32_t)(slot_va - (entry_va + w + 6u));
            e[w++] = 0xFF; e[w++] = 0x15; x64put32(e + w, disp); w += 4;
            e[w++] = 0x0F; e[w++] = 0x0B;
        }
    }

    /* Dynamic symbols, hash and relocations. */
    for (uint32_t i = 0; i < nimports; i++) {
        uint8_t *s = file + dynsym_off + (i + 1u) * 24u;
        x64put32(s, imp_name_off[i]);
        s[4] = 0x10;
    }
    for (uint32_t i = 0; i < nexports; i++) {
        uint8_t *s = file + dynsym_off + (1u + nimports + i) * 24u;
        x64put32(s, exp_name_off[i]);
        s[4] = (uint8_t)(0x10 | (exports[i].is_code ? 2 : 1));
        x64put16(s + 6, 1);
        uint64_t val = exports[i].is_code ? text_va + exports[i].offset
                                          : data_va + exports[i].offset;
        x64put64(s + 8, val);
    }
    for (uint32_t i = 0; i < nvars; i++) {
        uint8_t *s = file + dynsym_off + (1u + nimports + nexports + i) * 24u;
        x64put32(s, var_name_off[i]);
        s[4] = 0x11; /* STB_GLOBAL | STT_OBJECT */
        x64put16(s + 6, 1);
        x64put64(s + 8, exvars_va + i * 8u);
        x64put64(s + 16, 8);
    }
    uint32_t *buckets = calloc(nbucket, 4), *chains = calloc(nsyms, 4);
    if (!buckets || !chains) cf_die(0, "out of memory");
    for (uint32_t idx = 1; idx < nsyms; idx++) {
        const char *nm = idx <= nimports ? imports[idx - 1].name
                         : idx <= nimports + nexports ? exports[idx - 1 - nimports].name
                         : var_names[idx - 1 - nimports - nexports];
        uint32_t h = 0;
        for (const char *q = nm; *q; q++) {
            h = (h << 4) + (uint8_t)*q;
            uint32_t g = h & 0xf0000000u;
            if (g) h ^= g >> 24;
            h &= ~g;
        }
        uint32_t b = h % nbucket;
        chains[idx] = buckets[b];
        buckets[b] = idx;
    }
    x64put32(file + hash_off, nbucket);
    x64put32(file + hash_off + 4, nsyms);
    for (uint32_t i = 0; i < nbucket; i++)
        x64put32(file + hash_off + 8 + i * 4, buckets[i]);
    for (uint32_t i = 0; i < nsyms; i++)
        x64put32(file + hash_off + 8 + nbucket * 4 + i * 4, chains[i]);
    free(buckets); free(chains);
    uint32_t ridx = 0;
    for (uint32_t i = 0; i < nimports; i++, ridx++) {
        uint8_t *r = file + rela_off + ridx * 24u;
        x64put64(r, got_va + imports[i].got_off);
        x64put64(r + 8, ((uint64_t)(i + 1) << 32) | 6u); /* R_X86_64_GLOB_DAT */
    }
    if (shared) {
        for (uint32_t i = 0; i < agg->nptr; i++, ridx++) {
            X64Ptr *p = &agg->ptr[i];
            uint64_t target_va;
            if (p->space == 0) target_va = text_va + p->target;
            else if (p->space == 1) target_va = data_va + p->target;
            else if (p->space == 2) target_va = const_va + p->target;
            else target_va = 0;
            uint8_t *r = file + rela_off + ridx * 24u;
            x64put64(r, data_va + p->off);
            x64put64(r + 8, 8u); /* R_X86_64_RELATIVE */
            x64put64(r + 16, target_va + (uint64_t)p->addend);
        }
    }
    /* Dynamic table. */
    uint8_t *dyn = file + data_off_file + dynamic_rel;
    uint64_t dv[11][2];
    unsigned di = 0;
    dv[di][0] = 1; dv[di++][1] = needed_off;
    if (shared) { dv[di][0] = 14; dv[di++][1] = soname_off; }
    dv[di][0] = 4; dv[di++][1] = hash_va;
    dv[di][0] = 5; dv[di++][1] = dynstr_va;
    dv[di][0] = 6; dv[di++][1] = dynsym_va;
    dv[di][0] = 10; dv[di++][1] = dynstr_len;
    dv[di][0] = 11; dv[di++][1] = 24;
    dv[di][0] = 7; dv[di++][1] = rela_va;
    dv[di][0] = 8; dv[di++][1] = rela_size;
    dv[di][0] = 9; dv[di++][1] = 24;
    dv[di][0] = 0; dv[di++][1] = 0;
    for (unsigned i = 0; i < ndyn; i++) {
        x64put64(dyn + i * 16, dv[i][0]);
        x64put64(dyn + i * 16 + 8, dv[i][1]);
    }
    /* Program headers. */
    #define PHDR(p_, type_, flags_, off_, va_, fsz_, msz_, al_) do { \
        uint8_t *_p = (p_); memset(_p, 0, 56); \
        x64put32(_p + 0, (type_)); x64put32(_p + 4, (flags_)); \
        x64put64(_p + 8, (off_)); x64put64(_p + 16, (va_)); x64put64(_p + 24, (va_)); \
        x64put64(_p + 32, (fsz_)); x64put64(_p + 40, (msz_)); x64put64(_p + 48, (al_)); \
    } while (0)
    if (shared) {
        PHDR(file + 64 + 0 * 56, 1, 5, 0, base, rx_end, rx_end, X64_ELF_PAGE);
        PHDR(file + 64 + 1 * 56, 1, 6, data_off_file, rw_va, rw_file_size, rw_memsz, X64_ELF_PAGE);
        PHDR(file + 64 + 2 * 56, 2, 6, data_off_file + dynamic_rel, dynamic_va,
             dynamic_size, dynamic_size, 8);
        PHDR(file + 64 + 3 * 56, 0x6474e551u, 6, 0, 0, 0, 0, 16);
    } else {
        PHDR(file + 64 + 0 * 56, 6, 4, 64, base + 64, phnum * 56, phnum * 56, 8);
        PHDR(file + 64 + 1 * 56, 3, 4, interp_off, base + interp_off,
             interp_size, interp_size, 1);
        PHDR(file + 64 + 2 * 56, 1, 5, 0, base, rx_end, rx_end, X64_ELF_PAGE);
        PHDR(file + 64 + 3 * 56, 1, 6, data_off_file, rw_va, rw_file_size, rw_memsz, X64_ELF_PAGE);
        PHDR(file + 64 + 4 * 56, 2, 6, data_off_file + dynamic_rel, dynamic_va,
             dynamic_size, dynamic_size, 8);
        PHDR(file + 64 + 5 * 56, 0x6474e551u, 6, 0, 0, 0, 0, 16);
        if (note_size)
            PHDR(file + 64 + 6 * 56, 4, 4, note_off, base + note_off,
                 note_size, note_size, 4);
    }
    #undef PHDR
    static const uint8_t ident[16] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0};
    memcpy(file, ident, 7);
    file[7] = cf_elf_osabi_byte();
    x64put16(file + 16, shared ? 3 : 2);
    x64put16(file + 18, 62);
    x64put32(file + 20, 1);
    x64put64(file + 24, shared ? 0 : entry_va);
    x64put64(file + 32, 64);
    x64put64(file + 40, 0);
    x64put32(file + 48, 0);
    x64put16(file + 52, 64);
    x64put16(file + 54, 56);
    x64put16(file + 56, (uint16_t)phnum);
    FILE *out = fopen(path, "wb");
    bool ok = out && fwrite(file, 1, (size_t)file_size, out) == (size_t)file_size &&
              fclose(out) == 0;
    free(file); free(dynstr); free(imp_name_off); free(exp_name_off);
    free(imports); free(exports);
    if (!ok) {
        fprintf(stderr, "cfabric: cannot write '%s'\n", path);
        return 1;
    }
    return 0;
}

int cf_x64_link_elf_files(const char *const *paths, int count, const char *out_path, bool shared) {
    if (count <= 0) cf_die(0, "--link requires at least one input file");
    X64Agg agg;
    memset(&agg, 0, sizeof(agg));
    uint32_t saved = g_cf.cli_flags;
    g_cf.cli_flags &= ~CLI_HOSTED_EXE;
    g_cf.cli_flags |= CLI_HOSTED_OBJ;
    for (int i = 0; i < count; i++) {
        size_t n = strlen(paths[i]);
        if (!((n >= 2 && !strcmp(paths[i] + n - 2, ".c")) ||
              (n >= 2 && !strcmp(paths[i] + n - 2, ".i"))))
            cf_die(0, "self-contained linking supports C sources only ('%s')", paths[i]);
        const char *src = cf_load_source(paths[i]);
        if (!src) { fprintf(stderr, "%s\n", g_cf.last_err); x64_free_agg(&agg); g_cf.cli_flags = saved; return 1; }
        cf_frontend_compile(CF_LANG_C, src, paths[i]);
        if (x64_snapshot_unit(&agg)) { x64_free_agg(&agg); g_cf.cli_flags = saved; return 1; }
    }
    g_cf.cli_flags = saved;
    int rc = x64_elf_image(&agg, out_path, shared, out_path);
    x64_free_agg(&agg);
    return rc;
}

/* --- x86-64 ELF relocatable object -------------------------------------- */
typedef struct { char *name; uint32_t value; uint16_t shndx; uint8_t bind, type; } X64Osym;

int cf_x64_write_elf_object(const char *path) {
    X64Agg agg;
    memset(&agg, 0, sizeof(agg));
    if (x64_snapshot_unit(&agg)) { x64_free_agg(&agg); return 1; }
    /* Resolve extern names to defined symbols or keep undefined. */
    uint32_t maxsyms = 4 + agg.nsym + agg.nref + agg.nptr + 8;
    X64Osym *syms = calloc(maxsyms, sizeof(*syms));
    uint8_t *strtab = NULL; uint32_t str_len = 1, str_cap = 256;
    strtab = calloc(1, str_cap);
    if (!syms || !strtab) cf_die(0, "out of memory");
    uint32_t nsym = 0;
    /* null symbol */
    nsym = 1;
    /* section symbols: .text=1 .rodata=2 .data=3 .bss=4 */
    uint32_t sec_sym[4];
    const char *sec_names[4] = {".text", ".rodata", ".data", ".bss"};
    for (uint32_t i = 0; i < 4; i++) {
        sec_sym[i] = nsym;
        syms[nsym++] = (X64Osym){x64strdup(sec_names[i]), 0, (uint16_t)(i + 1), 0, 3};
    }
    uint32_t *agg_sym_idx = calloc(agg.nsym ? agg.nsym : 1, sizeof(*agg_sym_idx));
    if (!agg_sym_idx) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < agg.nsym; i++) {
        agg_sym_idx[i] = nsym;
        syms[nsym].name = x64strdup(agg.sym[i].name);
        syms[nsym].value = agg.sym[i].offset;
        syms[nsym].shndx = agg.sym[i].is_code ? 1 : 3;
        syms[nsym].bind = agg.sym[i].is_static ? 0 : 1;
        syms[nsym].type = agg.sym[i].is_code ? 2 : 1;
        nsym++;
    }
    #define X64_UNDEF(name_) ({ \
        const char *_nm = (name_); uint32_t _id = UINT32_MAX; \
        for (uint32_t _i = 0; _i < nsym; _i++) \
            if (syms[_i].shndx == 0 && syms[_i].name && !strcmp(syms[_i].name, _nm)) { _id = _i; break; } \
        if (_id == UINT32_MAX) { \
            _id = nsym++; syms[_id].name = x64strdup(_nm); syms[_id].bind = 1; syms[_id].type = 0; \
        } \
        _id; })
    typedef struct { uint32_t off, sym; uint32_t type; int64_t addend; } Rela;
    Rela *trel = NULL, *drel = NULL;
    uint32_t ntr = 0, ctr = 0, ndr = 0, cdr = 0;
    uint8_t *text = malloc(agg.code_len ? agg.code_len : 1);
    uint8_t *data = malloc(agg.data_len ? agg.data_len : 1);
    if (!text || !data) cf_die(0, "out of memory");
    if (agg.code_len) memcpy(text, agg.code, agg.code_len);
    if (agg.data_len) memcpy(data, agg.data, agg.data_len);
    for (uint32_t i = 0; i < agg.nref; i++) {
        X64Ref *r = &agg.refs[i];
        if (r->off + 7 > agg.code_len) continue;
        uint32_t symidx, type;
        int64_t addend = -4;
        if (r->space == 3) {
            int sid = x64_lookup(&agg, r->name);
            symidx = sid >= 0 ? agg_sym_idx[sid] : X64_UNDEF(r->name);
            type = 9; /* R_X86_64_GOTPCREL */
        } else if (r->space == 2) {
            symidx = sec_sym[1]; addend += r->target;
            type = 2; /* PC32 */
        } else if (r->space == 0 || r->space == 1) {
            uint32_t space = r->space;
            uint32_t best = 0; bool have = false;
            for (uint32_t k = 0; k < agg.nsym; k++)
                if ((agg.sym[k].is_code ? 0u : 1u) == space && agg.sym[k].offset <= r->target &&
                    (!have || agg.sym[k].offset > best)) { best = agg.sym[k].offset; have = true; symidx = agg_sym_idx[k]; }
            if (have) addend += r->target - best;
            else symidx = sec_sym[space == 0 ? 0 : 2] + 0, addend += r->target;
            type = 2;
        } else continue;
        /* leave placeholder disp zero */
        trel = x64grow(trel, &ctr, ntr + 1, sizeof(*trel));
        trel[ntr++] = (Rela){r->off + 3, symidx, type, addend};
    }
    for (uint32_t i = 0; i < agg.nptr; i++) {
        X64Ptr *p = &agg.ptr[i];
        if (p->off + 4 > agg.data_len) continue;
        uint32_t symidx; int64_t addend = p->addend;
        if (p->space == 3) {
            int sid = x64_lookup(&agg, p->name);
            symidx = sid >= 0 ? agg_sym_idx[sid] : X64_UNDEF(p->name);
        } else if (p->space == 2) {
            symidx = sec_sym[1]; addend += p->target;
        } else {
            uint32_t space = p->space;
            uint32_t best = 0; bool have = false;
            for (uint32_t k = 0; k < agg.nsym; k++)
                if ((agg.sym[k].is_code ? 0u : 1u) == space && agg.sym[k].offset <= p->target &&
                    (!have || agg.sym[k].offset > best)) { best = agg.sym[k].offset; have = true; symidx = agg_sym_idx[k]; }
            if (have) addend += p->target - best;
            else { symidx = sec_sym[space == 0 ? 0 : 2]; addend += p->target; }
        }
        x64put32(data + p->off, (uint32_t)addend);
        addend = 0;
        drel = x64grow(drel, &cdr, ndr + 1, sizeof(*drel));
        drel[ndr++] = (Rela){p->off, symidx, 1, addend}; /* R_X86_64_64 */
    }
    #undef X64_UNDEF
    /* Build .shstrtab and string table. */
    const char *shnames = "\0.text\0.rodata\0.data\0.bss\0.rela.text\0.rela.data\0.symtab\0.strtab\0.shstrtab";
    uint32_t sh_names_len = (uint32_t)(sizeof("\0.text\0.rodata\0.data\0.bss\0.rela.text\0.rela.data\0.symtab\0.strtab\0.shstrtab"));
    /* String table */
    size_t st_cap = 256; strtab = calloc(1, st_cap); strtab[0] = 0; str_len = 1;
    uint32_t *sym_name_off = calloc(nsym, sizeof(*sym_name_off));
    for (uint32_t i = 1; i < nsym; i++) {
        const char *nm = syms[i].name ? syms[i].name : "";
        size_t n = strlen(nm) + 1;
        if (str_len + n > st_cap) { while (str_len + n > st_cap) st_cap *= 2; strtab = realloc(strtab, st_cap); }
        sym_name_off[i] = str_len;
        memcpy(strtab + str_len, nm, n);
        str_len += (uint32_t)n;
    }
    uint32_t symtab_size = nsym * 24u;
    uint32_t rela_text_size = ntr * 24u, rela_data_size = ndr * 24u;
    uint32_t offset = 64;
    uint32_t o_text = offset; offset += agg.code_len; offset = x64align(offset, 1);
    uint32_t o_ro = offset; offset += agg.str_len; offset = x64align(offset, 8);
    uint32_t o_data = offset; offset += agg.data_len; offset = x64align(offset, 8);
    uint32_t o_rela_text = offset; offset += rela_text_size;
    uint32_t o_rela_data = x64align(offset, 8); offset = o_rela_data + rela_data_size;
    uint32_t o_symtab = x64align(offset, 8); offset = o_symtab + symtab_size;
    uint32_t o_strtab = offset; offset += str_len;
    uint32_t o_shstr = offset; offset += sh_names_len;
    uint32_t o_shdr = x64align(offset, 8);
    uint32_t nsec = 10; /* null + 8 sections + shstrtab */
    uint32_t total = o_shdr + nsec * 64u;
    uint8_t *file = calloc(1, total);
    if (!file) cf_die(0, "out of memory");
    if (agg.code_len) memcpy(file + o_text, text, agg.code_len);
    if (agg.str_len) memcpy(file + o_ro, agg.str, agg.str_len);
    if (agg.data_len) memcpy(file + o_data, data, agg.data_len);
    for (uint32_t i = 0; i < ntr; i++) {
        uint8_t *p = file + o_rela_text + i * 24u;
        x64put64(p, trel[i].off);
        x64put64(p + 8, ((uint64_t)trel[i].sym << 32) | trel[i].type);
        x64put64(p + 16, (uint64_t)trel[i].addend);
    }
    for (uint32_t i = 0; i < ndr; i++) {
        uint8_t *p = file + o_rela_data + i * 24u;
        x64put64(p, drel[i].off);
        x64put64(p + 8, ((uint64_t)drel[i].sym << 32) | drel[i].type);
        x64put64(p + 16, (uint64_t)drel[i].addend);
    }
    /* Symtab: locals first: null, section symbols, static agg syms; then globals. */
    uint32_t out = 1;
    for (uint32_t pass = 0; pass < 2; pass++) {
        if (pass == 0) {
            for (uint32_t i = 0; i < 4; i++) {
                uint8_t *p = file + o_symtab + out * 24u;
                x64put32(p, sym_name_off[sec_sym[i]]);
                p[4] = (uint8_t)((0 << 4) | 3); /* LOCAL SECTION */
                x64put16(p + 6, (uint16_t)(i + 1));
                out++;
            }
            for (uint32_t i = 0; i < agg.nsym; i++) {
                if (!agg.sym[i].is_static) continue;
                uint32_t id = agg_sym_idx[i];
                uint8_t *p = file + o_symtab + out * 24u;
                x64put32(p, sym_name_off[id]);
                p[4] = (uint8_t)((0 << 4) | (agg.sym[i].is_code ? 2 : 1));
                x64put16(p + 6, (uint16_t)(agg.sym[i].is_code ? 1 : 3));
                x64put64(p + 8, agg.sym[i].offset);
                out++;
            }
            x64put32(file + o_symtab + 4, out); /* sh_info */
        } else {
            for (uint32_t i = 0; i < agg.nsym; i++) {
                if (agg.sym[i].is_static) continue;
                uint32_t id = agg_sym_idx[i];
                uint8_t *p = file + o_symtab + out * 24u;
                x64put32(p, sym_name_off[id]);
                p[4] = (uint8_t)((1 << 4) | (agg.sym[i].is_code ? 2 : 1));
                x64put16(p + 6, (uint16_t)(agg.sym[i].is_code ? 1 : 3));
                x64put64(p + 8, agg.sym[i].offset);
                out++;
            }
            for (uint32_t i = 1; i < nsym; i++) {
                if (syms[i].shndx != 0) continue;
                uint8_t *p = file + o_symtab + out * 24u;
                x64put32(p, sym_name_off[i]);
                p[4] = (uint8_t)(1u << 4);
                x64put16(p + 6, 0);
                out++;
            }
        }
    }
    /* Fix sym indices used in relocations to match sorted output order. */
    /* Rebuild mapping from logical nsym to output index. */
    uint32_t *map = calloc(nsym, sizeof(*map));
    uint32_t oi = 1;
    for (uint32_t i = 0; i < 4; i++) map[sec_sym[i]] = oi++;
    for (uint32_t i = 0; i < agg.nsym; i++) if (agg.sym[i].is_static) map[agg_sym_idx[i]] = oi++;
    for (uint32_t i = 0; i < agg.nsym; i++) if (!agg.sym[i].is_static) map[agg_sym_idx[i]] = oi++;
    for (uint32_t i = 1; i < nsym; i++) if (syms[i].shndx == 0) map[i] = oi++;
    for (uint32_t i = 0; i < ntr; i++) {
        uint8_t *p = file + o_rela_text + i * 24u + 8;
        uint64_t info = 0; memcpy(&info, p, 8);
        uint64_t sym = info >> 32, type = info & 0xffffffffu;
        x64put64(p, ((uint64_t)map[sym] << 32) | type);
    }
    for (uint32_t i = 0; i < ndr; i++) {
        uint8_t *p = file + o_rela_data + i * 24u + 8;
        uint64_t info = 0; memcpy(&info, p, 8);
        uint64_t sym = info >> 32, type = info & 0xffffffffu;
        x64put64(p, ((uint64_t)map[sym] << 32) | type);
    }
    memcpy(file + o_strtab, strtab, str_len);
    memcpy(file + o_shstr, shnames, sh_names_len);
    /* Section headers. */
    uint8_t *sh = file + o_shdr;
    #define SHDR(idx_, nameoff_, type_, flags_, addr_, off_, size_, link_, info_, align_, entsize_) do { \
        uint8_t *_p = sh + (idx_) * 64u; \
        x64put32(_p + 0, (nameoff_)); x64put32(_p + 4, (type_)); x64put64(_p + 8, (flags_)); \
        x64put64(_p + 16, (addr_)); x64put64(_p + 24, (off_)); x64put64(_p + 32, (size_)); \
        x64put32(_p + 40, (link_)); x64put32(_p + 44, (info_)); \
        x64put64(_p + 48, (align_)); x64put64(_p + 56, (entsize_)); \
    } while (0)
    uint32_t n_off = 1;
    uint32_t n_text = n_off; n_off += 6;
    uint32_t n_ro = n_off; n_off += 8;
    uint32_t n_data = n_off; n_off += 6;
    uint32_t n_bss = n_off; n_off += 5;
    uint32_t n_rt = n_off; n_off += 11;
    uint32_t n_rd = n_off; n_off += 11;
    uint32_t n_sym = n_off; n_off += 8;
    uint32_t n_str = n_off; n_off += 8;
    uint32_t n_shstr = n_off;
    SHDR(1, n_text, 1, 6, 0, o_text, agg.code_len, 0, 0, 16, 0);
    SHDR(2, n_ro, 1, 2, 0, o_ro, agg.str_len, 0, 0, 1, 0);
    SHDR(3, n_data, 1, 3, 0, o_data, agg.data_len, 0, 0, 8, 0);
    SHDR(4, n_bss, 8, 3, 0, o_data + agg.data_len, 0, 0, 0, 8, 0);
    SHDR(5, n_rt, 4, 0x40, 0, o_rela_text, rela_text_size, 7, 1, 8, 24);
    SHDR(6, n_rd, 4, 0x40, 0, o_rela_data, rela_data_size, 7, 3, 8, 24);
    SHDR(7, n_sym, 2, 0, 0, o_symtab, symtab_size, 8, 1, 8, 24);
    SHDR(8, n_str, 3, 0, 0, o_strtab, str_len, 0, 0, 1, 0);
    SHDR(9, n_shstr, 3, 0, 0, o_shstr, sh_names_len, 0, 0, 1, 0);
    #undef SHDR
    static const uint8_t ident[16] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0};
    memcpy(file, ident, 7);
    file[7] = cf_elf_osabi_byte();
    x64put16(file + 16, 1); /* ET_REL */
    x64put16(file + 18, 62);
    x64put32(file + 20, 1);
    x64put64(file + 40, o_shdr);
    x64put16(file + 52, 64);
    x64put16(file + 54, 56);
    x64put16(file + 56, 0);
    x64put16(file + 58, 64);
    x64put16(file + 60, nsec);
    x64put16(file + 62, 9);
    FILE *outf = fopen(path, "wb");
    bool ok = outf && fwrite(file, 1, total, outf) == total && fclose(outf) == 0;
    if (!ok) fprintf(stderr, "cfabric: cannot write '%s'\n", path);
    free(file); free(text); free(data); free(trel); free(drel); free(map);
    for (uint32_t i = 0; i < nsym; i++) free(syms[i].name);
    for (uint32_t i = 0; i < 4; i++) free((char *)NULL);
    free(syms); free(agg_sym_idx); free(sym_name_off); free(strtab);
    x64_free_agg(&agg);
    return ok ? 0 : 1;
}

/* --- x86-64 Mach-O object and linked images ----------------------------- */
static void mo_put32be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static char *mo_name(const char *name) {
    if (!strncmp(name, "cf.", 3) || !strncmp(name, ".L", 2)) return x64strdup(name);
    char buf[CF_IDENT_SIZE + 4];
    if (name[0] == '_') snprintf(buf, sizeof(buf), "%s", name);
    else snprintf(buf, sizeof(buf), "_%s", name);
    return x64strdup(buf);
}

static void mo_section_header(uint8_t *p, const char *sect, const char *seg,
                              uint64_t addr, uint64_t size, uint32_t off,
                              uint32_t align, uint32_t flags) {
    memset(p, 0, 80);
    strncpy((char *)p, sect, 15);
    strncpy((char *)p + 16, seg, 15);
    x64put64(p + 32, addr);
    x64put64(p + 40, size);
    x64put32(p + 48, off);
    x64put32(p + 52, align);
    x64put32(p + 64, flags);
}
static void mo_segment_header(uint8_t *p, const char *name, uint64_t vmaddr, uint64_t vmsize,
                              uint64_t fileoff, uint64_t filesize, uint32_t maxprot,
                              uint32_t initprot, uint32_t nsects) {
    memset(p, 0, 72);
    x64put32(p, 0x19);
    x64put32(p + 4, 72 + nsects * 80);
    if (name) strncpy((char *)p + 8, name, 15);
    x64put64(p + 24, vmaddr);
    x64put64(p + 32, vmsize);
    x64put64(p + 40, fileoff);
    x64put64(p + 48, filesize);
    x64put32(p + 56, maxprot);
    x64put32(p + 60, initprot);
    x64put32(p + 64, nsects);
}

/* Relocation packing: 8-byte Mach-O x86_64 relocation. */
static void mo_reloc(uint8_t *p, uint32_t addr, uint32_t sym, uint32_t pcrel,
                     uint32_t len, uint32_t ext, uint32_t type) {
    x64put32(p, addr);
    uint32_t word = (sym & 0xffffffu) | ((pcrel & 1u) << 24) |
                    ((len & 3u) << 25) | ((ext & 1u) << 27) | ((type & 0xfu) << 28);
    x64put32(p + 4, word);
}

int cf_x64_write_macho_object(const char *path) {
    X64Agg agg;
    memset(&agg, 0, sizeof(agg));
    if (x64_snapshot_unit(&agg)) { x64_free_agg(&agg); return 1; }
    /* Symbol table: statics/locals first, then external definitions, then
     * undefined imports. */
    uint32_t maxsyms = agg.nsym + agg.nref + agg.nptr + 8;
    struct { char *name; uint8_t type, sect; uint16_t desc; uint64_t value; uint32_t orig; uint8_t is_static, space; uint32_t off; } *sym =
        calloc(maxsyms, sizeof(*sym));
    if (!sym) cf_die(0, "out of memory");
    uint32_t nsym = 0;
    uint32_t *agg_sym_idx = calloc(agg.nsym ? agg.nsym : 1, sizeof(*agg_sym_idx));
    if (!agg_sym_idx) cf_die(0, "out of memory");
    for (uint32_t pass = 0; pass < 2; pass++) {
        for (uint32_t i = 0; i < agg.nsym; i++) {
            if (agg.sym[i].is_static != (pass == 0)) continue;
            agg_sym_idx[i] = nsym;
            sym[nsym].name = mo_name(agg.sym[i].name);
            sym[nsym].type = (uint8_t)(0x0e | (agg.sym[i].is_static ? 0 : 0x01));
            sym[nsym].sect = agg.sym[i].is_code ? 1 : 3;
            sym[nsym].off = agg.sym[i].offset;
            sym[nsym].space = agg.sym[i].is_code ? 0 : 1;
            sym[nsym].is_static = agg.sym[i].is_static;
            nsym++;
        }
    }
    #define MO_UNDEF(name_) ({ \
        const char *_src = (name_); char *_mn = mo_name(_src); uint32_t _id = UINT32_MAX; \
        for (uint32_t _i = 0; _i < nsym; _i++) \
            if (sym[_i].sect == 0 && sym[_i].name && !strcmp(sym[_i].name, _mn)) { _id = _i; break; } \
        if (_id == UINT32_MAX) { \
            _id = nsym++; sym[_id].name = _mn; sym[_id].type = 0x01; sym[_id].sect = 0; \
        } else free(_mn); \
        _id; })

    /* Find a defined symbol for an offset in a space (0 code, 1 data). */
    #define MO_SYM_FOR(space_, off_) ({ \
        uint32_t _best = UINT32_MAX; uint32_t _bo = 0; bool _have = false; \
        for (uint32_t _i = 0; _i < agg.nsym; _i++) { \
            if ((agg.sym[_i].is_code ? 0u : 1u) != (uint32_t)(space_)) continue; \
            if (agg.sym[_i].offset <= (off_) && (!_have || agg.sym[_i].offset > _bo)) { \
                _have = true; _bo = agg.sym[_i].offset; _best = agg_sym_idx[_i]; \
            } \
        } \
        _best; })

    /* Build relocations (in memory first). */
    typedef struct { uint32_t addr, sym; uint8_t pcrel, len, ext, type; } MoRel;
    MoRel *trel = NULL, *drel = NULL;
    uint32_t ntr = 0, ctr = 0, ndr = 0, cdr = 0;
    uint8_t *code = malloc(agg.code_len ? agg.code_len : 1);
    uint8_t *data = malloc(agg.data_len ? agg.data_len : 1);
    if (!code || !data) cf_die(0, "out of memory");
    if (agg.code_len) memcpy(code, agg.code, agg.code_len);
    if (agg.data_len) memcpy(data, agg.data, agg.data_len);
    for (uint32_t i = 0; i < agg.nref; i++) {
        X64Ref *r = &agg.refs[i];
        if (r->off + 7 > agg.code_len) continue;
        MoRel rel = {r->off + 3, 0, 1, 2, 1, 0};
        if (r->space == 3) {
            int sid = x64_lookup(&agg, r->name);
            if (sid >= 0) {
                rel.sym = agg_sym_idx[sid];
                rel.type = 1; /* SIGNED */
            } else {
                code[r->off + 1] = 0x8b;
                rel.sym = MO_UNDEF(r->name);
                rel.type = 3; /* GOT_LOAD */
            }
        } else if (r->space == 2) {
            rel.ext = 0; rel.sym = 2; /* __const section */
            rel.type = 1;
            x64put32(code + r->off + 3, r->target);
        } else {
            uint32_t sid = MO_SYM_FOR(r->space, r->target);
            if (sid != UINT32_MAX) {
                rel.sym = sid; rel.type = 1;
                uint32_t baseoff = r->space == 0 ? 0 : 0;
                (void)baseoff;
                /* addend is encoded in the instruction displacement */
                uint32_t owner_off = 0;
                for (uint32_t k = 0; k < agg.nsym; k++)
                    if (agg_sym_idx[k] == sid) { owner_off = agg.sym[k].offset; break; }
                x64put32(code + r->off + 3, r->target - owner_off);
            } else {
                rel.ext = 0; rel.sym = r->space == 0 ? 1 : 3;
                rel.type = 1;
                x64put32(code + r->off + 3, r->target);
            }
        }
        trel = x64grow(trel, &ctr, ntr + 1, sizeof(*trel));
        trel[ntr++] = rel;
    }
    for (uint32_t i = 0; i < agg.nptr; i++) {
        X64Ptr *p = &agg.ptr[i];
        if (p->off + 8 > agg.data_len) continue;
        MoRel rel = {p->off, 0, 0, 3, 1, 0};
        if (p->space == 3) {
            int sid = x64_lookup(&agg, p->name);
            rel.sym = sid >= 0 ? agg_sym_idx[sid] : MO_UNDEF(p->name);
        } else if (p->space == 2) {
            rel.ext = 0; rel.sym = 2;
            x64put64(data + p->off, (uint64_t)p->target + (uint64_t)p->addend);
        } else {
            uint32_t sid = MO_SYM_FOR(p->space, p->target);
            if (sid != UINT32_MAX) {
                rel.sym = sid;
                uint32_t owner_off = 0;
                for (uint32_t k = 0; k < agg.nsym; k++)
                    if (agg_sym_idx[k] == sid) { owner_off = agg.sym[k].offset; break; }
                x64put64(data + p->off, (uint64_t)(p->target - owner_off) + (uint64_t)p->addend);
            } else {
                rel.ext = 0; rel.sym = p->space == 0 ? 1 : 3;
                x64put64(data + p->off, (uint64_t)p->target + (uint64_t)p->addend);
            }
        }
        drel = x64grow(drel, &cdr, ndr + 1, sizeof(*drel));
        drel[ndr++] = rel;
    }
    #undef MO_UNDEF
    #undef MO_SYM_FOR

    /* Section layout inside the object. */
    uint32_t first = 32 + 72 + 4 * 80 + 24 + 24 + 80;
    uint32_t addr = 0;
    uint64_t sec_addr[4] = {0};
    uint32_t sec_off[4] = {0}, sec_size[4] = {agg.code_len, agg.str_len, agg.data_len, 0};
    const char *sect_names[4] = {"__text", "__const", "__data", "__bss"};
    const char *seg_names[4] = {"__TEXT", "__TEXT", "__DATA", "__DATA"};
    uint32_t sec_align[4] = {4, 0, 3, 3};
    uint32_t sec_flags[4] = {0x80000400u, 0, 0, 0};
    sec_addr[0] = 0;
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t a = 1u << sec_align[i];
        addr = x64align(addr, a);
        sec_addr[i] = addr;
        addr += sec_size[i];
    }
    uint32_t vmsize = addr;
    uint32_t off = first;
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t a = 1u << sec_align[i];
        off = x64align(off, a);
        sec_off[i] = off;
        if (i != 3) off += sec_size[i];
    }
    off = x64align(off, 4);
    uint32_t reloff_text = off; off += ntr * 8;
    off = x64align(off, 4);
    uint32_t reloff_data = off; off += ndr * 8;
    uint32_t symoff = x64align(off, 8);
    off = symoff + nsym * 16;
    uint32_t stroff = off;
    uint32_t strsize = 1;
    char **sym_nm = calloc(nsym ? nsym : 1, sizeof(*sym_nm));
    uint32_t *strx = calloc(nsym ? nsym : 1, sizeof(*strx));
    if (!sym_nm || !strx) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < nsym; i++) {
        const char *nm = sym[i].name ? sym[i].name : "";
        strx[i] = strsize;
        strsize += (uint32_t)strlen(nm) + 1;
        (void)sym_nm;
    }
    uint32_t total = x64align(stroff + strsize, 8);
    uint8_t *file = calloc(1, total);
    if (!file) cf_die(0, "out of memory");
    /* Header. */
    x64put32(file, 0xfeedfacfu);
    x64put32(file + 4, 0x01000007u);
    x64put32(file + 8, 3);
    x64put32(file + 12, 1); /* MH_OBJECT */
    x64put32(file + 16, 4);
    x64put32(file + 20, 72 + 4 * 80 + 24 + 24 + 80);
    x64put32(file + 24, 0);
    x64put32(file + 28, 0);
    /* Segment command. */
    mo_segment_header(file + 32, "", 0, vmsize, first, 0, 7, 7, 4);
    x64put64(file + 32 + 40, 0); /* fileoff? keep 0 like apple objects */
    x64put64(file + 32 + 48, vmsize);
    for (uint32_t i = 0; i < 4; i++) {
        uint8_t *sh = file + 32 + 72 + i * 80;
        mo_section_header(sh, sect_names[i], seg_names[i],
                          sec_addr[i], sec_size[i], sec_off[i], sec_align[i], sec_flags[i]);
        if (i == 0) { x64put32(sh + 56, reloff_text); x64put32(sh + 60, ntr); }
        if (i == 2) { x64put32(sh + 56, reloff_data); x64put32(sh + 60, ndr); }
    }
    uint8_t *cmd = file + 32 + 72 + 4 * 80;
    x64put32(cmd, 0x32); x64put32(cmd + 4, 24);
    x64put32(cmd + 8, 1); x64put32(cmd + 12, 0x000b0000u);
    x64put32(cmd + 16, 0x000b0000u); x64put32(cmd + 20, 0);
    cmd += 24;
    x64put32(cmd, 2); x64put32(cmd + 4, 24);
    x64put32(cmd + 8, symoff); x64put32(cmd + 12, nsym);
    x64put32(cmd + 16, stroff); x64put32(cmd + 20, strsize);
    cmd += 24;
    uint32_t nloc = 0;
    for (uint32_t i = 0; i < nsym; i++) if (sym[i].sect && !(sym[i].type & 1)) nloc++;
    uint32_t nextdef = 0;
    for (uint32_t i = 0; i < nsym; i++) if (sym[i].sect && (sym[i].type & 1)) nextdef++;
    uint32_t nundef = 0;
    for (uint32_t i = 0; i < nsym; i++) if (!sym[i].sect) nundef++;
    x64put32(cmd, 11); x64put32(cmd + 4, 80);
    x64put32(cmd + 8, 0); x64put32(cmd + 12, nloc);
    x64put32(cmd + 16, nloc); x64put32(cmd + 20, nextdef);
    x64put32(cmd + 24, nloc + nextdef); x64put32(cmd + 28, nundef);
    /* contents */
    if (agg.code_len) memcpy(file + sec_off[0], code, agg.code_len);
    if (agg.str_len) memcpy(file + sec_off[1], agg.str, agg.str_len);
    if (agg.data_len) memcpy(file + sec_off[2], data, agg.data_len);
    for (uint32_t i = 0; i < ntr; i++)
        mo_reloc(file + reloff_text + i * 8, trel[i].addr, trel[i].sym, trel[i].pcrel,
                 trel[i].len, trel[i].ext, trel[i].type);
    for (uint32_t i = 0; i < ndr; i++)
        mo_reloc(file + reloff_data + i * 8, drel[i].addr, drel[i].sym, drel[i].pcrel,
                 drel[i].len, drel[i].ext, drel[i].type);
    uint8_t *strp = file + stroff;
    strp[0] = 0;
    uint32_t spos = 1;
    for (uint32_t i = 0; i < nsym; i++) {
        const char *nm = sym[i].name ? sym[i].name : "";
        size_t n = strlen(nm) + 1;
        memcpy(strp + spos, nm, n);
        x64put32(file + symoff + i * 16, strx[i]);
        uint8_t *p = file + symoff + i * 16;
        uint8_t type = sym[i].type;
        uint64_t val = 0;
        if (sym[i].sect == 1 || sym[i].sect == 3)
            val = sec_addr[sym[i].sect - 1] + sym[i].off;
        p[4] = type;
        p[5] = sym[i].sect;
        x64put16(p + 6, sym[i].desc);
        x64put64(p + 8, val);
        spos += (uint32_t)n;
    }
    FILE *out = fopen(path, "wb");
    bool ok = out && fwrite(file, 1, total, out) == total && fclose(out) == 0;
    if (!ok) fprintf(stderr, "cfabric: cannot write '%s'\n", path);
    free(file); free(code); free(data); free(trel); free(drel);
    for (uint32_t i = 0; i < nsym; i++) free(sym[i].name);
    free(sym); free(agg_sym_idx); free(sym_nm); free(strx);
    x64_free_agg(&agg);
    return ok ? 0 : 1;
}

/* Mach-O ad-hoc signature (same format as the arm64 writer). */
static uint32_t mo_codesign(uint8_t *file, uint64_t sig_off, uint64_t text_size,
                            const char *identifier, uint8_t **out) {
    uint32_t ident_len = (uint32_t)strlen(identifier) + 1;
    uint32_t nslots = (uint32_t)((sig_off + 4095) / 4096);
    uint32_t cd_len = 88 + ident_len + nslots * 32;
    uint32_t sig_len = (uint32_t)x64align(20 + cd_len, 8);
    uint8_t *sig = calloc(1, sig_len ? sig_len : 1);
    uint8_t *p = sig;
    #define BE32(v) do { mo_put32be(p, (uint32_t)(v)); p += 4; } while (0)
    BE32(0xfade0cc0u); BE32(20u + cd_len); BE32(1); BE32(0); BE32(20);
    BE32(0xfade0c02u); BE32(cd_len); BE32(0x00020400u); BE32(0x00020002u);
    BE32(88u + ident_len); BE32(88); BE32(0); BE32(nslots); BE32((uint32_t)sig_off);
    *p++ = 32; *p++ = 2; *p++ = 0; *p++ = 12;
    BE32(0); BE32(0); BE32(0); BE32(0);
    BE32(0); BE32(0); /* codeLimit64 */
    BE32(0); BE32(0); /* execSegBase */
    BE32((uint32_t)(text_size >> 32)); BE32((uint32_t)text_size);
    BE32(0); BE32(1);
    memcpy(p, identifier, ident_len); p += ident_len;
    for (uint32_t i = 0; i < nslots; i++) {
        uint64_t start = (uint64_t)i * 4096, end = start + 4096;
        if (end > sig_off) end = sig_off;
        uint8_t hash[32] = {0};
        if (file) cf_sha256(file + start, (size_t)(end - start), hash);
        memcpy(p, hash, 32); p += 32;
    }
    #undef BE32
    *out = sig;
    return sig_len;
}

/* Export trie for x86-64 dylibs. */
typedef struct MoTrie { struct MoTrie *child, *sibling; char ch; bool term; uint64_t addr; uint64_t off; } MoTrie;
static MoTrie *mo_trie_insert(MoTrie *n, char ch) {
    MoTrie **link = &n->child;
    while (*link && (*link)->ch < ch) link = &(*link)->sibling;
    if (*link && (*link)->ch == ch) return *link;
    MoTrie *x = calloc(1, sizeof(*x));
    if (!x) cf_die(0, "out of memory");
    x->ch = ch; x->sibling = *link; *link = x;
    return x;
}
static void mo_trie_free(MoTrie *n) {
    while (n) { MoTrie *nx = n->sibling; mo_trie_free(n->child); free(n); n = nx; }
}
typedef struct { uint8_t *p; size_t len, cap; } MoBuf;
static void mo_buf(MoBuf *b, const void *data, size_t n) {
    if (b->len + n > b->cap) {
        size_t c = b->cap ? b->cap * 2 : 64;
        while (c < b->len + n) c *= 2;
        b->p = realloc(b->p, c); if (!b->p) cf_die(0, "out of memory");
        b->cap = c;
    }
    if (n) memcpy(b->p + b->len, data, n);
    b->len += n;
}
static void mo_u8(MoBuf *b, uint8_t v) { mo_buf(b, &v, 1); }
static void mo_uleb(MoBuf *b, uint64_t v) {
    do { uint8_t x = (uint8_t)(v & 0x7f); v >>= 7; if (v) x |= 0x80; mo_u8(b, x); } while (v);
}
static void mo_trie_node(MoTrie *n, MoBuf *out, bool *changed) {
    if (n->off != out->len) { n->off = out->len; *changed = true; }
    if (n->term) { MoBuf t = {0}; mo_uleb(&t, 0); mo_uleb(&t, n->addr); mo_uleb(out, t.len);
                   mo_buf(out, t.p, t.len); free(t.p); }
    else mo_u8(out, 0);
    uint32_t cnt = 0;
    for (MoTrie *c = n->child; c; c = c->sibling) cnt++;
    mo_uleb(out, cnt);
    for (MoTrie *c = n->child; c; c = c->sibling) { mo_u8(out, (uint8_t)c->ch); mo_u8(out, 0); mo_uleb(out, c->off); }
    for (MoTrie *c = n->child; c; c = c->sibling) mo_trie_node(c, out, changed);
}

static int x64_macho_image(X64Agg *agg, const char *path, const char *identifier,
                           bool dylib, const char *install_name) {
    if (!dylib && !agg->has_main) { fprintf(stderr, "cfabric: --exe requires main()\n"); return 1; }
    X64Import *imports = calloc(512, sizeof(*imports));
    X64Export *exports = calloc((agg->nsym ? agg->nsym : 1) + 1, sizeof(*exports));
    uint32_t nimports = 0, nexports = 0;
    if (!imports || !exports) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < agg->nref; i++) {
        X64Ref *r = &agg->refs[i];
        if (r->space != 3) continue;
        int sid = x64_lookup(agg, r->name);
        if (sid >= 0) { r->space = agg->sym[sid].is_code ? 0 : 1; r->target = agg->sym[sid].offset; }
        else {
            int idx = x64_imp_find(imports, nimports, r->name);
            if (idx < 0) {
                idx = (int)nimports++;
                snprintf(imports[idx].name, sizeof(imports[idx].name), "%s", r->name);
            }
            r->target = (uint32_t)idx;
        }
    }
    for (uint32_t i = 0; i < agg->nptr; i++) {
        X64Ptr *p = &agg->ptr[i];
        if (p->space != 3) continue;
        int sid = x64_lookup(agg, p->name);
        if (sid >= 0) { p->space = agg->sym[sid].is_code ? 0 : 1; p->target = agg->sym[sid].offset; }
        else { fprintf(stderr, "cfabric: imported data pointer '%s' is not supported in Mach-O\n", p->name); return 1; }
    }
    int exit_imp = -1;
    if (!dylib) {
        exit_imp = x64_imp_find(imports, nimports, "exit");
        if (exit_imp < 0) {
            exit_imp = (int)nimports++;
            snprintf(imports[exit_imp].name, sizeof(imports[exit_imp].name), "exit");
        }
    }
    for (uint32_t i = 0; i < agg->nsym; i++) {
        if (!agg->sym[i].is_export || agg->sym[i].is_static) continue;
        if (!strncmp(agg->sym[i].name, "cf.", 3) || !strncmp(agg->sym[i].name, ".L", 2)) continue;
        bool dup = false;
        for (uint32_t j = 0; j < nexports; j++) if (!strcmp(exports[j].name, agg->sym[i].name)) dup = true;
        if (dup) continue;
        snprintf(exports[nexports].name, sizeof(exports[nexports].name), "%s", agg->sym[i].name);
        exports[nexports].is_code = agg->sym[i].is_code;
        exports[nexports].offset = agg->sym[i].offset;
        nexports++;
    }
    qsort(exports, nexports, sizeof(*exports), x64_def_cmp);
    const char *ident = identifier ? identifier : "a.out";
    const char *idname = install_name ? install_name : ident;
    uint32_t idpad = (uint32_t)x64align((uint32_t)strlen(idname) + 1, 8);
    uint32_t cmds_size = dylib ? (808u + idpad) : 912u;
    uint32_t text_off = x64align(32u + cmds_size, 16);
    uint32_t entry_rel = x64align(agg->code_len, 16);
    uint32_t entry_size = dylib ? 0 : 64u;
    uint32_t text_sec_size = entry_rel + entry_size;
    uint32_t const_off = x64align(text_off + text_sec_size, 4);
    uint32_t const_size = agg->str_len;
    uint32_t text_vmsize = x64align(const_off + const_size, 0x1000u);
    uint32_t data_off = text_vmsize;
    uint32_t got_size = nimports * 8u;
    uint32_t data_rel = x64align(got_size, 8);
    uint32_t data_size = agg->data_len;
    uint32_t data_filesize = x64align(data_rel + data_size, 0x1000u);
    if (!data_filesize) data_filesize = 0x1000u;
    uint32_t data_vmsize = data_filesize;
    uint64_t base = dylib ? 0 : 0x100000000ULL;
    uint64_t code_va = base + text_off;
    uint64_t const_va = base + const_off;
    uint64_t entry_va = code_va + entry_rel;
    uint64_t data_va = base + data_off;
    uint64_t got_va = data_va;
    uint64_t globals_va = data_va + data_rel;

    /* Bind/rebase buffers. */
    uint32_t data_seg = dylib ? 1 : 2;
    MoBuf bind = {0}, rebase = {0};
    for (uint32_t i = 0; i < nimports; i++) {
        char sym[CF_IDENT_SIZE + 2];
        snprintf(sym, sizeof(sym), "_%s", imports[i].name);
        mo_u8(&bind, 0x11); mo_u8(&bind, 0x40);
        mo_buf(&bind, sym, strlen(sym) + 1);
        mo_u8(&bind, 0x51); mo_u8(&bind, (uint8_t)(0x70 | (data_seg & 0xf)));
        mo_uleb(&bind, i * 8u);
        mo_u8(&bind, 0x90);
    }
    mo_u8(&bind, 0);
    /* Rebase data pointers once layout values are known; collect offsets. */
    uint32_t *rebase_offs = calloc(agg->nptr ? agg->nptr : 1, sizeof(*rebase_offs));
    if (!rebase_offs) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < agg->nptr; i++) {
        rebase_offs[i] = data_rel + agg->ptr[i].off;
        mo_u8(&rebase, 0x10 | 1); /* pointer type */
        mo_u8(&rebase, (uint8_t)(0x20 | (data_seg & 0xf)));
        mo_uleb(&rebase, rebase_offs[i]);
        mo_u8(&rebase, 0x50 | 1);
    }
    mo_u8(&rebase, 0);

    /* Export trie. */
    MoBuf exptrie = {0};
    if (dylib) {
        MoTrie root = {0};
        for (uint32_t i = 0; i < nexports; i++) {
            char nm[CF_IDENT_SIZE + 2];
            snprintf(nm, sizeof(nm), "_%s", exports[i].name);
            MoTrie *n = &root;
            for (const char *q = nm; *q; q++) n = mo_trie_insert(n, *q);
            n->term = true;
            uint64_t va = exports[i].is_code ? code_va + exports[i].offset
                                             : globals_va + exports[i].offset;
            n->addr = va - base;
        }
        for (int pass = 0; pass < 16; pass++) {
            MoBuf next = {0}; bool changed = false;
            mo_trie_node(&root, &next, &changed);
            free(exptrie.p); exptrie = next;
            if (!changed) break;
        }
        mo_trie_free(root.child);
    }

    /* Symbol table (exports then imports). */
    MoBuf nlist = {0}, strtab = {0};
    mo_u8(&strtab, 0);
    uint32_t *undef_idx = calloc(nimports ? nimports : 1, sizeof(*undef_idx));
    for (uint32_t i = 0; i < nexports; i++) {
        char nm[CF_IDENT_SIZE + 2];
        snprintf(nm, sizeof(nm), "_%s", exports[i].name);
        uint32_t sx = (uint32_t)strtab.len;
        mo_buf(&strtab, nm, strlen(nm) + 1);
        uint64_t va = exports[i].is_code ? code_va + exports[i].offset
                                         : globals_va + exports[i].offset;
        x64put32((uint8_t[4]){0}, 0); /* placeholder */
        MoBuf tmp = {0}; uint8_t b[16] = {0};
        x64put32(b, sx); b[4] = 0x0f; b[5] = (uint8_t)(exports[i].is_code ? 1 : 4);
        x64put64(b + 8, va);
        mo_buf(&nlist, b, 16);
        free(tmp.p);
    }
    for (uint32_t i = 0; i < nimports; i++) {
        char nm[CF_IDENT_SIZE + 2];
        snprintf(nm, sizeof(nm), "_%s", imports[i].name);
        uint32_t sx = (uint32_t)strtab.len;
        mo_buf(&strtab, nm, strlen(nm) + 1);
        undef_idx[i] = nexports + i;
        uint8_t b[16] = {0};
        x64put32(b, sx); b[4] = 0x01;
        mo_buf(&nlist, b, 16);
    }
    uint32_t nsyms = nexports + nimports;
    MoBuf indirect = {0};
    for (uint32_t i = 0; i < nimports; i++) {
        uint8_t b[4]; x64put32(b, undef_idx[i]); mo_buf(&indirect, b, 4);
    }

    uint64_t linkedit_off = (uint64_t)data_off + data_vmsize;
    uint64_t linkedit_va = base + linkedit_off;
    uint64_t rebase_off = x64align((uint32_t)linkedit_off, 8);
    uint64_t bind_off = x64align((uint32_t)(rebase_off + rebase.len), 8);
    uint64_t export_off = x64align((uint32_t)(bind_off + bind.len), 8);
    uint64_t symoff = x64align((uint32_t)(export_off + exptrie.len), 8);
    uint64_t stroff = symoff + nlist.len;
    uint64_t indirect_off = x64align((uint32_t)(stroff + strtab.len), 8);
    uint64_t sig_off = x64align((uint32_t)(indirect_off + indirect.len), 16);
    uint8_t *sig = NULL;
    uint32_t sig_size = mo_codesign(NULL, sig_off, text_sec_size, ident, &sig);
    uint64_t linkedit_filesize = sig_off + sig_size - linkedit_off;
    uint64_t file_size = sig_off + sig_size;

    uint8_t *file = calloc(1, (size_t)file_size);
    if (!file) cf_die(0, "cannot allocate Mach-O x64 image");
    if (agg->code_len) memcpy(file + text_off, agg->code, agg->code_len);
    if (const_size) memcpy(file + const_off, agg->str, const_size);
    if (data_size) memcpy(file + data_off + data_rel, agg->data, data_size);
    /* Patch refs. */
    for (uint32_t i = 0; i < agg->nref; i++) {
        X64Ref *r = &agg->refs[i];
        if (r->off + 7 > agg->code_len) continue;
        uint64_t target_va; bool got = false;
        if (r->space == 0) target_va = code_va + r->target;
        else if (r->space == 1) target_va = globals_va + r->target;
        else if (r->space == 2) target_va = const_va + r->target;
        else { target_va = got_va + (uint64_t)r->target * 8u; got = true; }
        uint8_t *loc = file + text_off + r->off;
        loc[1] = got ? 0x8bu : 0x8du;
        int32_t disp = (int32_t)((int64_t)target_va - (int64_t)(code_va + r->off + 7u));
        x64put32(loc + 3, (uint32_t)disp);
    }
    for (uint32_t i = 0; i < agg->nptr; i++) {
        X64Ptr *p = &agg->ptr[i];
        if (p->off + 8 > data_size) continue;
        uint64_t target_va;
        if (p->space == 0) target_va = code_va + p->target;
        else if (p->space == 1) target_va = globals_va + p->target;
        else if (p->space == 2) target_va = const_va + p->target;
        else target_va = 0;
        x64put64(file + data_off + data_rel + p->off, target_va + (uint64_t)p->addend);
    }
    /* Entry stub. */
    if (!dylib) {
        uint8_t *e = file + text_off + entry_rel;
        uint32_t w = 0;
        for (uint32_t i = 0; i < agg->ninits; i++) {
            e[w++] = 0xE8;
            x64put32(e + w, (uint32_t)(int64_t)(code_va + agg->inits[i] - (entry_va + w + 4u)));
            w += 4;
        }
        e[w++] = 0x48; e[w++] = 0x83; e[w++] = 0xEC; e[w++] = 0x28;
        e[w++] = 0x48; e[w++] = 0x89; e[w++] = 0x7C; e[w++] = 0x24; e[w++] = 0x08;
        e[w++] = 0x48; e[w++] = 0x89; e[w++] = 0x74; e[w++] = 0x24; e[w++] = 0x10;
        e[w++] = 0x48; e[w++] = 0x89; e[w++] = 0x54; e[w++] = 0x24; e[w++] = 0x18;
        e[w++] = 0x48; e[w++] = 0x8B; e[w++] = 0x7C; e[w++] = 0x24; e[w++] = 0x08;
        e[w++] = 0x48; e[w++] = 0x8B; e[w++] = 0x74; e[w++] = 0x24; e[w++] = 0x10;
        e[w++] = 0x48; e[w++] = 0x8B; e[w++] = 0x54; e[w++] = 0x24; e[w++] = 0x18;
        uint64_t main_va = code_va + agg->main_off;
        e[w++] = 0xE8;
        x64put32(e + w, (uint32_t)(int64_t)(main_va - (entry_va + w + 4u)));
        w += 4;
        e[w++] = 0x89; e[w++] = 0xC7;
        uint64_t slot_va = got_va + (uint64_t)exit_imp * 8u;
        e[w++] = 0xFF; e[w++] = 0x15;
        x64put32(e + w, (uint32_t)(slot_va - (entry_va + w + 4u)));
        w += 4;
        e[w++] = 0xCC;
    }
    memcpy(file + rebase_off, rebase.p, rebase.len);
    memcpy(file + bind_off, bind.p, bind.len);
    if (exptrie.len) memcpy(file + export_off, exptrie.p, exptrie.len);
    memcpy(file + symoff, nlist.p, nlist.len);
    memcpy(file + stroff, strtab.p, strtab.len);
    memcpy(file + indirect_off, indirect.p, indirect.len);

    /* Load commands. */
    uint8_t *c = file + 32;
    uint8_t *c0 = c;
    if (!dylib) { mo_segment_header(c, "__PAGEZERO", 0, base, 0, 0, 0, 0, 0); c += 72; }
    mo_segment_header(c, "__TEXT", base, text_vmsize, 0, text_vmsize, 5, 5, 2); c += 72;
    mo_section_header(c, "__text", "__TEXT", code_va, text_sec_size, text_off, 4, 0x80000400u); c += 80;
    mo_section_header(c, "__const", "__TEXT", const_va, const_size, const_off, 4, 0); c += 80;
    mo_segment_header(c, "__DATA", data_va, data_vmsize, data_off, data_filesize, 3, 3, 2); c += 72;
    mo_section_header(c, "__got", "__DATA", got_va, got_size, data_off, 3, 0x6u); c += 80;
    mo_section_header(c, "__data", "__DATA", globals_va, data_size, data_off + data_rel, 3, 0); c += 80;
    mo_segment_header(c, "__LINKEDIT", linkedit_va, x64align((uint32_t)linkedit_filesize, 0x1000u),
                      linkedit_off, linkedit_filesize, 1, 1, 0); c += 72;
    /* LC_DYLD_INFO_ONLY */
    x64put32(c, 0x80000022u); x64put32(c + 4, 48);
    x64put32(c + 8, (uint32_t)rebase_off); x64put32(c + 12, (uint32_t)rebase.len);
    x64put32(c + 16, (uint32_t)bind_off); x64put32(c + 20, (uint32_t)bind.len);
    x64put32(c + 24, 0); x64put32(c + 28, 0);
    x64put32(c + 32, 0); x64put32(c + 36, 0);
    x64put32(c + 40, dylib ? (uint32_t)export_off : 0u);
    x64put32(c + 44, dylib ? (uint32_t)exptrie.len : 0u);
    c += 48;
    /* LC_SYMTAB */
    x64put32(c, 2); x64put32(c + 4, 24);
    x64put32(c + 8, (uint32_t)symoff); x64put32(c + 12, nsyms);
    x64put32(c + 16, (uint32_t)stroff); x64put32(c + 20, (uint32_t)strtab.len); c += 24;
    /* LC_DYSYMTAB */
    x64put32(c, 0xb); x64put32(c + 4, 80);
    x64put32(c + 8, 0); x64put32(c + 12, 0);
    x64put32(c + 16, 0); x64put32(c + 20, nexports);
    x64put32(c + 24, nexports); x64put32(c + 28, nimports);
    memset(c + 32, 0, 24);
    x64put32(c + 56, (uint32_t)indirect_off); x64put32(c + 60, nimports);
    memset(c + 64, 0, 16); c += 80;
    if (!dylib) {
        x64put32(c, 0xe); x64put32(c + 4, 32); x64put32(c + 8, 12);
        memcpy(c + 12, "/usr/lib/dyld", 14); memset(c + 26, 0, 6); c += 32;
    } else {
        x64put32(c, 0xd); x64put32(c + 4, 24 + idpad);
        x64put32(c + 8, 24); x64put32(c + 12, 2);
        x64put32(c + 16, 0x10000); x64put32(c + 20, 0x10000);
        memset(c + 24, 0, idpad);
        memcpy(c + 24, idname, strlen(idname) + 1);
        c += 24 + idpad;
    }
    /* LC_BUILD_VERSION */
    x64put32(c, 0x32); x64put32(c + 4, 24); x64put32(c + 8, 1);
    x64put32(c + 12, 0x000b0000u); x64put32(c + 16, 0x000b0000u); x64put32(c + 20, 0); c += 24;
    if (!dylib) {
        x64put32(c, 0x80000028u); x64put32(c + 4, 24);
        x64put64(c + 8, text_off + entry_rel); x64put64(c + 16, 0); c += 24;
    }
    /* LC_LOAD_DYLIB libSystem */
    x64put32(c, 0xc); x64put32(c + 4, 56); x64put32(c + 8, 24); x64put32(c + 12, 2);
    x64put32(c + 16, 0x05070000u); x64put32(c + 20, 0x00010000u);
    memcpy(c + 24, "/usr/lib/libSystem.B.dylib", 27); memset(c + 51, 0, 5); c += 56;
    /* LC_CODE_SIGNATURE */
    x64put32(c, 0x1d); x64put32(c + 4, 16);
    x64put32(c + 8, (uint32_t)sig_off); x64put32(c + 12, sig_size); c += 16;
    if ((uint32_t)(c - c0) != cmds_size) {
        fprintf(stderr, "cfabric: internal Mach-O x64 load-command size mismatch (%u != %u)\n",
                (unsigned)(c - c0), cmds_size);
        return 1;
    }
    x64put32(file, 0xfeedfacfu);
    x64put32(file + 4, 0x01000007u);
    x64put32(file + 8, 3);
    x64put32(file + 12, dylib ? 6u : 2u);
    x64put32(file + 16, dylib ? 10u : 12u);
    x64put32(file + 20, (uint32_t)(c - c0));
    x64put32(file + 24, dylib ? 0x00100085u : 0x00000085u);
    x64put32(file + 28, 0);
    uint8_t *sig2 = NULL;
    uint32_t sig2_size = mo_codesign(file, sig_off, text_sec_size, ident, &sig2);
    if (sig2_size != sig_size) { fprintf(stderr, "Mach-O x64 signature size mismatch\n"); return 1; }
    memcpy(file + sig_off, sig2, sig2_size);
    free(sig); free(sig2);
    FILE *out = fopen(path, "wb");
    bool ok = out && fwrite(file, 1, (size_t)file_size, out) == (size_t)file_size && fclose(out) == 0;
    if (!ok) fprintf(stderr, "cfabric: cannot write '%s'\n", path);
    free(file); free(imports); free(exports); free(rebase.p); free(bind.p); free(exptrie.p);
    free(nlist.p); free(strtab.p); free(indirect.p); free(undef_idx); free(rebase_offs);
    return ok ? 0 : 1;
}

static int x64_macho_single(const char *path, const char *identifier, bool dylib,
                            const char *install_name) {
    X64Agg agg;
    memset(&agg, 0, sizeof(agg));
    if (x64_snapshot_unit(&agg)) { x64_free_agg(&agg); return 1; }
    int rc = x64_macho_image(&agg, path, identifier, dylib, install_name);
    x64_free_agg(&agg);
    return rc;
}

int cf_x64_write_macho_dylib(const char *path, const char *identifier, const char *install_name) {
    return x64_macho_single(path, identifier, true, install_name);
}

int cf_x64_link_macho_files(const char *const *paths, int count, const char *out_path, bool shared) {
    if (count <= 0) cf_die(0, "--link requires at least one input file");
    X64Agg agg;
    memset(&agg, 0, sizeof(agg));
    uint32_t saved = g_cf.cli_flags;
    g_cf.cli_flags &= ~CLI_HOSTED_EXE;
    g_cf.cli_flags |= CLI_HOSTED_OBJ;
    for (int i = 0; i < count; i++) {
        size_t n = strlen(paths[i]);
        if (!((n >= 2 && !strcmp(paths[i] + n - 2, ".c")) ||
              (n >= 2 && !strcmp(paths[i] + n - 2, ".i"))))
            cf_die(0, "self-contained linking supports C sources only ('%s')", paths[i]);
        const char *src = cf_load_source(paths[i]);
        if (!src) { fprintf(stderr, "%s\n", g_cf.last_err); x64_free_agg(&agg); g_cf.cli_flags = saved; return 1; }
        cf_frontend_compile(CF_LANG_C, src, paths[i]);
        if (x64_snapshot_unit(&agg)) { x64_free_agg(&agg); g_cf.cli_flags = saved; return 1; }
    }
    g_cf.cli_flags = saved;
    const char *ident = strrchr(out_path, '/');
    ident = ident ? ident + 1 : out_path;
    if (!ident[0]) ident = "a.out";
    int rc = x64_macho_image(&agg, out_path, ident, shared, out_path);
    x64_free_agg(&agg);
    if (rc == 0) chmod(out_path, 0755);
    return rc;
}
