/* Self-contained x86-64 ELF object writer and multi-TU ELF linker.
 *
 * x86-64 object mode emits position-independent code with recorded object
 * references (a 7-byte RIP-relative LEA/MOV placeholder).  This module
 * snapshots one translation unit (or merges several), relocates those
 * references, serializes pointer initializers, and writes ELF32? no: ELF64
 * relocatable objects, executables and shared libraries in-process. */
#include "cfabric_ir.h"
#include "x64_elf.h"
#include "x64_imports.h"
#include "cf_names.h"
#include "arch/object.h"
#include "cf_elf.h"
#include "dwarf.h"
#include "frontend/frontend.h"
#include "policy.h"
#include "util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define X64_ELF_BASE 0x400000ULL
#define X64_ELF_PAGE 0x1000u

typedef struct {
    uint32_t off;        /* code offset in merged code */
    uint8_t  space;      /* 0 code, 1 data, 2 string, 3 extern, 4 TLS sym */
    uint8_t  is_var, call, jmp, raw, tls, literal, abs64;
    uint32_t target;     /* resolved offset, import index or TLS sym index */
    int64_t  addend;
    char    *name;
} X64Ref;

typedef struct {
    uint32_t off;        /* data offset in merged data */
    uint8_t  space;      /* 0 code, 1 data, 2 string, 3 extern */
    uint8_t  width;
    uint8_t  init_kind;
    uint8_t  is_var, literal;
    uint8_t  pc_rel;
    uint32_t target;
    int64_t  addend;
    char    *name;
} X64Ptr;

typedef struct {
    char    *name;
    uint8_t  is_code, is_static, is_export, is_tls, is_tbss;
    uint32_t offset;
    uint32_t size;
    uint32_t tlv_off;   /* descriptor offset in Mach-O __thread_vars */
} X64Sym;

typedef struct {
    uint32_t off;      /* text offset of a 32-bit DTPOFF32 immediate */
    uint32_t target;   /* aggregate TLS symbol index */
    int64_t addend;
} X64TlsOff;

typedef struct {
    uint8_t *code; uint32_t code_len, code_cap;
    uint8_t *data; uint32_t data_len, data_cap;
    uint8_t *str;  uint32_t str_len,  str_cap;
    uint32_t code_align, str_align;
    uint8_t *tdata; uint32_t tdata_len, tdata_cap;
    uint32_t tbss_size, tls_align;
    X64Ref *refs; uint32_t nref, ref_cap;
    X64Ptr *ptr; uint32_t nptr, ptr_cap;
    X64Sym *sym; uint32_t nsym, sym_cap;
    CfNames definitions;
    X64TlsOff *tlsoff; uint32_t ntlsoff, tlsoff_cap;
    uint32_t *inits; uint32_t ninits, init_cap;
    char **init_ext; uint32_t ninit_ext, init_ext_cap;
    uint32_t main_off;
    bool has_main;
} X64Agg;

typedef struct { uint8_t *buf; uint32_t size, cap, cursor; X64Ptr *ptrs; uint32_t nptr, cap_ptr; bool skip; } X64DataBuild;

static void *x64grow(void *p, uint32_t *cap, uint32_t need, size_t item) {
    if (need <= *cap) return p;
    uint32_t n = *cap ? *cap : 16;
    while (n < need) n = n > UINT32_MAX / 2 ? need : n * 2;
    if (n > SIZE_MAX / item) cf_die(0, "x86-64 object buffer too large");
    void *q = realloc(p, (size_t)n * item);
    if (!q) cf_die(0, "cannot allocate x86-64 object buffer");
    *cap = n;
    return q;
}
static uint32_t x64append(uint8_t **buf, uint32_t *len, uint32_t *cap,
                          const void *src, uint32_t n) {
    if (n > UINT32_MAX - *len) cf_die(0, "x86-64 section too large");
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
    d->buf = x64grow(d->buf, &d->cap, limit, 1);
    memset(d->buf + d->size, 0, limit - d->size);
    d->size = limit;
}
static void x64d_begin(void *ctx, const GlobalVar *var, bool initialized) {
    X64DataBuild *d = ctx; (void)initialized;
    d->skip = var->thread_local;
    d->cursor = var->data_off;
    if (!d->skip) x64_need(d, d->cursor);
}
static void x64d_zeros(void *ctx, uint32_t count) {
    X64DataBuild *d = ctx;
    if (d->skip) { d->cursor += count; return; }
    x64_need(d, d->cursor + count); d->cursor += count;
}
static void x64d_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    X64DataBuild *d = ctx;
    if (d->skip) { d->cursor += count; return; }
    x64_need(d, d->cursor + count);
    if (bytes) memcpy(d->buf + d->cursor, bytes, count);
    d->cursor += count;
}
static void x64d_pointer(void *ctx, const GlobalInit *init) {
    X64DataBuild *d = ctx;
    if (d->skip) { d->cursor += cf_mem_width(init->mem_kind); return; }
    uint32_t width = cf_mem_width(init->mem_kind);
    x64_need(d, d->cursor + width);
    d->ptrs = x64grow(d->ptrs, &d->cap_ptr, d->nptr + 1, sizeof(*d->ptrs));
    d->ptrs[d->nptr++] = (X64Ptr){d->cursor, 0, (uint8_t)width,
                                  (uint8_t)init->sym_kind, 0, 0, init->pc_rel,
                                  init->sym_id, init->val, NULL};
    d->cursor += width;
}
static void x64d_static_bss(void *ctx, uint32_t size) { (void)ctx; (void)size; }
static const CfObjectGlobals x64_data_writer = {
    x64d_begin, x64d_zeros, x64d_bytes, x64d_pointer, NULL, x64d_static_bss
};

static const char *x64_extern_name(const ExternFn *ef) {
    return ef->asm_label ? g_cf.str_pool + ef->asm_label - 1 : ef->name;
}

/* Per-TU TLS layout builder used when snapshotting a C translation unit. */
typedef struct {
    uint8_t *tdata;
    uint32_t tdata_size, tdata_cap, tbss_size, align;
    uint32_t *loff;
    uint8_t *ltbss;
    uint32_t cursor;
    int current;
    bool skip;
} X64TlsUnit;

static uint32_t x64_tls_align_up(uint32_t v, uint32_t a) {
    if (a <= 1) return v;
    return (v + a - 1u) & ~(a - 1u);
}

static void x64_tls_need(X64TlsUnit *u, uint32_t limit) {
    if (limit <= u->tdata_cap) return;
    uint32_t cap = u->tdata_cap ? u->tdata_cap : 64;
    while (cap < limit) cap *= 2;
    uint8_t *grown = realloc(u->tdata, cap);
    if (!grown) cf_die(0, "cannot allocate x86-64 TLS template");
    memset(grown + u->tdata_cap, 0, cap - u->tdata_cap);
    u->tdata = grown;
    u->tdata_cap = cap;
}

static void x64_tls_begin(void *ctx, const GlobalVar *var, bool initialized) {
    X64TlsUnit *u = ctx;
    u->current = -1;
    u->skip = true;
    if (!var->thread_local) return;
    uint32_t id = (uint32_t)(var - g_cf.globals);
    uint32_t raw = var->alignment ? var->alignment : cf_type_align(var->type);
    if (raw < 1) raw = 1;
    uint32_t align = 1;
    while (align < raw && align < (1u << 20)) align <<= 1;
    if (align > u->align) u->align = align;
    if (initialized) {
        uint32_t off = x64_tls_align_up(u->tdata_size, align);
        uint32_t end = off + var->byte_size;
        x64_tls_need(u, end);
        if (end > u->tdata_size) memset(u->tdata + u->tdata_size, 0, end - u->tdata_size);
        u->tdata_size = end;
        u->loff[id] = off;
        u->ltbss[id] = 0;
        u->cursor = off;
    } else {
        uint32_t off = x64_tls_align_up(u->tbss_size, align);
        u->tbss_size = off + var->byte_size;
        u->loff[id] = off;
        u->ltbss[id] = 1;
        u->cursor = off;
    }
    u->current = (int)id;
    u->skip = false;
}

static void x64_tls_zeros(void *ctx, uint32_t count) {
    X64TlsUnit *u = ctx;
    if (u->skip) return;
    if (!u->ltbss[u->current]) {
        x64_tls_need(u, u->cursor + count);
        memset(u->tdata + u->cursor, 0, count);
    }
    u->cursor += count;
}

static void x64_tls_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    X64TlsUnit *u = ctx;
    if (u->skip) return;
    if (!u->ltbss[u->current]) {
        x64_tls_need(u, u->cursor + count);
        if (bytes) memcpy(u->tdata + u->cursor, bytes, count);
        else memset(u->tdata + u->cursor, 0, count);
    }
    u->cursor += count;
}

static void x64_tls_pointer(void *ctx, const GlobalInit *init) {
    X64TlsUnit *u = ctx;
    (void)init;
    if (!u->skip)
        cf_die(0, "pointer initializers in x86-64 TLS templates are unsupported by this writer");
}

static const CfObjectGlobals x64_tls_writer = {
    x64_tls_begin, x64_tls_zeros, x64_tls_bytes, x64_tls_pointer, NULL, NULL
};

static int x64_snapshot_unit(X64Agg *agg) {
    X64DataBuild xd = {0};
    x64_need(&xd, g_cf.data_used);
    if (!cf_object_write_globals(&xd, &x64_data_writer)) {
        free(xd.buf); free(xd.ptrs); return 1;
    }
    X64TlsUnit tu = {0};
    uint32_t nglob = g_cf.global_count ? g_cf.global_count : 1;
    tu.loff = malloc(nglob * sizeof(*tu.loff));
    tu.ltbss = calloc(nglob, 1);
    if (!tu.loff || !tu.ltbss) cf_die(0, "cannot allocate x86-64 TLS layout");
    for (uint32_t i = 0; i < nglob; i++) tu.loff[i] = UINT32_MAX;
    if (!cf_object_write_globals(&tu, &x64_tls_writer)) {
        free(xd.buf); free(xd.ptrs); free(tu.tdata); free(tu.loff); free(tu.ltbss);
        return 1;
    }
    uint32_t code_base = x64append(&agg->code, &agg->code_len, &agg->code_cap,
                                   g_cf.jit_buf, g_cf.jit_len);
    uint32_t str_base = x64append(&agg->str, &agg->str_len, &agg->str_cap,
                                  g_cf.str_pool, g_cf.str_used);
    uint32_t data_base = x64append(&agg->data, &agg->data_len, &agg->data_cap,
                                   xd.buf, xd.size);
    uint32_t tls_align = tu.align ? tu.align : 1;
    if (tls_align > agg->tls_align) agg->tls_align = tls_align;
    uint32_t td_base = 0, tb_base = 0;
    if (tu.tdata_size) {
        td_base = x64align(agg->tdata_len, tls_align);
        if (td_base > agg->tdata_len) {
            uint8_t z[16] = {0};
            while (agg->tdata_len < td_base) {
                uint32_t n = td_base - agg->tdata_len > 16 ? 16 : td_base - agg->tdata_len;
                x64append(&agg->tdata, &agg->tdata_len, &agg->tdata_cap, z, n);
            }
        }
        td_base = x64append(&agg->tdata, &agg->tdata_len, &agg->tdata_cap,
                            tu.tdata, tu.tdata_size);
    } else {
        td_base = agg->tdata_len;
    }
    if (tu.tbss_size) {
        tb_base = x64align(agg->tbss_size, tls_align);
        agg->tbss_size = tb_base + tu.tbss_size;
    } else {
        tb_base = agg->tbss_size;
    }

    uint32_t *gid_sym = calloc(nglob, sizeof(*gid_sym));
    if (!gid_sym) cf_die(0, "cannot allocate x86-64 TLS symbol map");
    for (uint32_t i = 0; i < nglob; i++) gid_sym[i] = UINT32_MAX;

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
        s.is_export = !core->is_static && !strstr(s.name, "__cf_") &&
                      core->visibility != VIS_HIDDEN && core->visibility != VIS_INTERNAL;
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
        if (var->thread_local && tu.ltbss[i] == 0 && tu.loff[i] == UINT32_MAX) continue;
        X64Sym s;
        memset(&s, 0, sizeof(s));
        if (var->is_static) {
            char local[64];
            snprintf(local, sizeof(local), "cf.local.%s.%u.%u",
                     var->thread_local ? "tls" : "data", code_base, i);
            s.name = x64strdup(local);
        } else s.name = x64strdup(var->name);
        s.is_static = var->is_static ? 1 : 0;
        s.is_export = !var->is_static && !strstr(s.name, "__cf_") &&
                      var->visibility != VIS_HIDDEN && var->visibility != VIS_INTERNAL;
        if (var->thread_local) {
            if (tu.ltbss[i] == 0 && tu.loff[i] == UINT32_MAX) continue;
            s.is_tls = 1;
            s.is_tbss = tu.ltbss[i];
            s.offset = (s.is_tbss ? tb_base : td_base) + tu.loff[i];
            s.size = var->byte_size;
        } else {
            s.offset = data_base + var->data_off;
        }
        gid_sym[i] = agg->nsym;
        agg->sym = x64grow(agg->sym, &agg->sym_cap, agg->nsym + 1, sizeof(*agg->sym));
        agg->sym[agg->nsym++] = s;
    }

    for (size_t i = 0; i < cf_object_ref_count(); i++) {
        uint32_t off, target; enum CfObjectTarget kind; unsigned reg; int64_t addend;
        cf_object_ref_get_ex(i, &off, &kind, &target, &reg, &addend);
        (void)reg;
        X64Ref rec;
        memset(&rec, 0, sizeof(rec));
        rec.off = code_base + off;
        rec.addend = addend;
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
            rec.literal = ef->asm_label != 0;
            rec.name = x64strdup(x64_extern_name(ef));
            rec.is_var = ef->is_var ? 1 : 0;
            break;
        }
        case CF_OBJ_CORE_ABS64: {
            /* Absolute 64-bit function address is an ELF-image-only form for
             * now; keep Mach-O object snapshots rejecting it as before. */
            if (cf_target_darwin() || target >= g_cf.core_count) {
                free(xd.buf); free(xd.ptrs); return 1;
            }
            rec.abs64 = 1;
            if (g_cf.cores[target].is_defined) {
                rec.space = 0;
                rec.target = code_base + g_cf.cores[target].jit_offset;
                break;
            }
            const char *nm = g_cf.cores[target].name;
            uint32_t xe = UINT32_MAX;
            for (uint32_t k = 0; k < g_cf.extern_count; k++)
                if (!strcmp(x64_extern_name(&g_cf.externs[k]), nm)) { xe = k; break; }
            if (xe == UINT32_MAX) { free(xd.buf); free(xd.ptrs); return 1; }
            rec.space = 3;
            rec.name = x64strdup(nm);
            rec.is_var = g_cf.externs[xe].is_var ? 1 : 0;
            break;
        }
        case CF_OBJ_GLOBAL_ABS64:
            if (cf_target_darwin()) { free(xd.buf); free(xd.ptrs); return 1; }
            rec.abs64 = 1;
            rec.space = 1;
            rec.target = data_base + target;
            break;
        case CF_OBJ_EXTERN_ABS64:
            if (cf_target_darwin() || target >= g_cf.extern_count) {
                free(xd.buf); free(xd.ptrs); return 1;
            }
            rec.abs64 = 1;
            rec.space = 3;
            rec.literal = g_cf.externs[target].asm_label != 0;
            rec.name = x64strdup(x64_extern_name(&g_cf.externs[target]));
            rec.is_var = g_cf.externs[target].is_var ? 1 : 0;
            break;
        case CF_OBJ_PLT_EXTERN:
            if (target >= g_cf.extern_count) { free(xd.buf); free(xd.ptrs); return 1; }
            rec.space = 3;
            rec.call = 1;
            rec.name = x64strdup(x64_extern_name(&g_cf.externs[target]));
            break;
        case CF_OBJ_PC32_EXTERN:
            if (target >= g_cf.extern_count) { free(xd.buf); free(xd.ptrs); return 1; }
            rec.space = 3;
            rec.name = x64strdup(x64_extern_name(&g_cf.externs[target]));
            break;
        case CF_OBJ_ABS32_EXTERN:
            /* Aggregated image linking has no imm32-to-extern form. */
            free(xd.buf); free(xd.ptrs); return 1;
        case CF_OBJ_TLS_GLOBAL:
        case CF_OBJ_TLSGD_GLOBAL: {
            uint32_t def = cf_global_definition(target);
            if (def >= g_cf.global_count || gid_sym[def] == UINT32_MAX) {
                free(xd.buf); free(xd.ptrs); return 1;
            }
            rec.tls = kind == CF_OBJ_TLSGD_GLOBAL ? 2 : 1;
            rec.space = 4;
            rec.target = gid_sym[def];
            break;
        }
        case CF_OBJ_TLS_EXTERN:
        case CF_OBJ_TLSGD_EXTERN:
            if (target >= g_cf.extern_count) { free(xd.buf); free(xd.ptrs); return 1; }
            rec.tls = kind == CF_OBJ_TLSGD_EXTERN ? 2 : 1;
            rec.space = 3;
            rec.literal = g_cf.externs[target].asm_label != 0;
            rec.name = x64strdup(x64_extern_name(&g_cf.externs[target]));
            rec.is_var = 1;
            break;
        case CF_OBJ_TLSDESC_GLOBAL: {
            uint32_t def = cf_global_definition(target);
            if (def >= g_cf.global_count || gid_sym[def] == UINT32_MAX) {
                free(xd.buf); free(xd.ptrs); return 1;
            }
            rec.tls = 3;
            rec.space = 4;
            rec.target = gid_sym[def];
            break;
        }
        case CF_OBJ_TLSDESC_EXTERN:
            if (target >= g_cf.extern_count) { free(xd.buf); free(xd.ptrs); return 1; }
            rec.tls = 3;
            rec.space = 3;
            rec.literal = g_cf.externs[target].asm_label != 0;
            rec.name = x64strdup(x64_extern_name(&g_cf.externs[target]));
            rec.is_var = 1;
            break;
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
            rec.literal = ef->asm_label != 0;
            rec.name = x64strdup(x64_extern_name(ef));
            rec.is_var = ef->is_var ? 1 : 0;
            break;
        }
        default: break;
        }
        agg->ptr = x64grow(agg->ptr, &agg->ptr_cap, agg->nptr + 1, sizeof(*agg->ptr));
        agg->ptr[agg->nptr++] = rec;
    }
    free(gid_sym);
    free(tu.tdata); free(tu.loff); free(tu.ltbss);
    free(xd.buf); free(xd.ptrs);
    return 0;
}

/* Build once after merging all units. Preserve the first external
 * definition even when static symbols share its spelling. */
static bool x64_index_symbols(X64Agg *agg, bool check_tls) {
    for (uint32_t i = 0; i < agg->nsym; i++) {
        const X64Sym *s = &agg->sym[i];
        if (s->is_static) continue;
        uint32_t first = cf_names_add(&agg->definitions, 0, s->name, i);
        if (check_tls && first != i && (s->is_tls || agg->sym[first].is_tls)) {
            fprintf(stderr, "cfabric: duplicate definition of x86-64 Mach-O TLS symbol '%s'\n", s->name);
            return false;
        }
    }
    return true;
}

static int x64_lookup(const X64Agg *agg, const char *name) {
    uint32_t id = cf_names_find(&agg->definitions, 0, cf_str_cstr(name));
    return id == UINT32_MAX ? -1 : (int)id;
}

static void x64_free_agg(X64Agg *agg) {
    cf_names_free(&agg->definitions);
    free(agg->code); free(agg->data); free(agg->str); free(agg->tdata);
    for (uint32_t i = 0; i < agg->nref; i++) free(agg->refs[i].name);
    for (uint32_t i = 0; i < agg->nptr; i++) free(agg->ptr[i].name);
    for (uint32_t i = 0; i < agg->nsym; i++) free(agg->sym[i].name);
    free(agg->refs); free(agg->ptr); free(agg->sym); free(agg->tlsoff);
    free(agg->inits);
    for (uint32_t i = 0; i < agg->ninit_ext; i++) free(agg->init_ext[i]);
    free(agg->init_ext);
    memset(agg, 0, sizeof(*agg));
}

/* --- Dynamic ELF image (ET_EXEC and ET_DYN) ------------------------------ */
typedef struct {
    const char *name;
    uint8_t is_code, is_tls, is_tbss;
    uint32_t offset, size, sym;
} X64Export;

static int x64_def_cmp(const void *ap, const void *bp) {
    const X64Export *a = ap, *b = bp;
    int by_name = strcmp(a->name, b->name);
    return by_name ? by_name : (a->sym > b->sym) - (a->sym < b->sym);
}

/* Both formats need sorted exports. Keep the first visible definition
 * of each name, which may differ from the first definition for linking. */
static X64Export *x64_exports(const X64Agg *agg, bool macho, uint32_t *count) {
    X64Export *out = calloc(agg->nsym ? agg->nsym : 1, sizeof(*out));
    if (!out) cf_die(0, "cannot allocate x86-64 exports");
    uint32_t n = 0;
    for (uint32_t i = 0; i < agg->nsym; i++) {
        const X64Sym *s = &agg->sym[i];
        if (!s->is_export || s->is_static) continue;
        if (!strncmp(s->name, "cf.", 3) || !strncmp(s->name, ".L", 2)) continue;
        uint32_t offset = macho && s->is_tls ? s->tlv_off : s->offset;
        out[n++] = (X64Export){s->name, s->is_code, s->is_tls, s->is_tbss, offset, s->size, i};
    }
    qsort(out, n, sizeof(*out), x64_def_cmp);
    uint32_t kept = 0;
    for (uint32_t i = 0; i < n; i++)
        if (!kept || strcmp(out[kept - 1].name, out[i].name)) out[kept++] = out[i];
    *count = kept;
    return out;
}

/* --- Read a CFabric-generated x86-64 ELF relocatable object ------------ */
typedef struct {
    uint8_t space;      /* 0 code, 1 data, 2 rodata, 3 undefined, 4 ignored,
                         * 5 TLS tdata, 6 TLS tbss */
    uint8_t is_code, is_global, is_var, is_tls, is_tbss;
    uint32_t off, size;
    const char *name;
} X64ObjSym;


static uint16_t x64rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t x64rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t x64rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static const char *x64_obj_shname(const uint8_t *file, uint64_t shoff, uint16_t shentsize,
                                  uint32_t idx, uint32_t shstr_off, uint64_t shstr_size) {
    const uint8_t *sh = file + shoff + (uint64_t)idx * shentsize;
    uint32_t name = x64rd32(sh + 0);
    if (name >= shstr_size) return "";
    return (const char *)(file + shstr_off + name);
}

static uint32_t x64_obj_align(uint32_t v, uint64_t align) {
    if (align <= 1) return v;
    if ((align & (align - 1)) || align > 4096) align = 16;
    return (uint32_t)(((uint64_t)v + align - 1) & ~(align - 1));
}

static uint32_t x64_obj_align_norm(uint64_t align) {
    if (align <= 1) return 1;
    if ((align & (align - 1)) || align > 4096) return 16;
    return (uint32_t)align;
}

/* _TLS_MODULE_BASE_ names the start of a module's TLS template.  Clang's
 * x86-64 TLSDESC dialect uses it for local-dynamic style accesses followed by
 * R_X86_64_DTPOFF32 offsets. */
static uint32_t x64_agg_module_base(X64Agg *agg) {
    for (uint32_t i = 0; i < agg->nsym; i++)
        if (agg->sym[i].is_tls && !strcmp(agg->sym[i].name, "_TLS_MODULE_BASE_"))
            return i;
    X64Sym s;
    memset(&s, 0, sizeof(s));
    s.name = x64strdup("_TLS_MODULE_BASE_");
    s.is_static = 1;
    s.is_tls = 1;
    s.offset = 0;
    s.size = 0;
    uint32_t id = agg->nsym;
    agg->sym = x64grow(agg->sym, &agg->sym_cap, agg->nsym + 1, sizeof(*agg->sym));
    agg->sym[agg->nsym++] = s;
    return id;
}

static int x64_load_elf_object(X64Agg *agg, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cfabric: cannot open '%s'\n", path); return 1; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 1; }
    long lsize = ftell(f);
    if (lsize < 64 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return 1; }
    size_t fsize = (size_t)lsize;
    uint8_t *file = malloc(fsize);
    if (!file || fread(file, 1, fsize, f) != fsize) { fclose(f); free(file); return 1; }
    fclose(f);
    if (memcmp(file, "\x7f""ELF", 4) != 0 || file[4] != 2 || file[5] != 1 ||
        x64rd16(file + 16) != 1 || x64rd16(file + 18) != 62) {
        fprintf(stderr, "cfabric: '%s' is not an x86-64 ELF relocatable object\n", path);
        free(file); return 1;
    }
    uint64_t shoff = x64rd64(file + 40);
    uint16_t shentsize = x64rd16(file + 58), shnum = x64rd16(file + 60), shstrndx = x64rd16(file + 62);
    if (!shoff || shentsize < 64 || shstrndx >= shnum ||
        shoff + (uint64_t)shnum * shentsize > fsize) {
        fprintf(stderr, "cfabric: malformed ELF object '%s'\n", path);
        free(file); return 1;
    }
    const uint8_t *shstr = file + shoff + (uint64_t)shstrndx * shentsize;
    uint32_t shstr_off = (uint32_t)x64rd64(shstr + 24);
    uint64_t shstr_size = x64rd64(shstr + 32);
    if ((uint64_t)shstr_off + shstr_size > fsize) {
        fprintf(stderr, "cfabric: malformed ELF object string table '%s'\n", path);
        free(file); return 1;
    }
    int sym_sec = -1, str_sec = -1;
    uint8_t *sec_kind = calloc(shnum, 1);
    uint8_t *sec_tbss = calloc(shnum, 1);
    uint32_t *sec_base = calloc(shnum, sizeof(*sec_base));
    if (!sec_kind || !sec_tbss || !sec_base) cf_die(0, "out of memory");
    #define X64_SH(i_) (file + shoff + (uint64_t)(i_) * shentsize)
    for (uint32_t i = 0; i < shnum; i++) {
        const uint8_t *sh = X64_SH(i);
        uint32_t type = x64rd32(sh + 4);
        uint64_t flags = x64rd64(sh + 8);
        const char *name = x64_obj_shname(file, shoff, shentsize, i, shstr_off, shstr_size);
        if (!strcmp(name, ".symtab")) sym_sec = (int)i;
        else if (!strcmp(name, ".strtab")) str_sec = (int)i;
        int kind = cf_object_section_class(name, type, flags);
        if (kind == CF_OSEC_TEXT || kind == CF_OSEC_RO ||
            kind == CF_OSEC_DATA || kind == CF_OSEC_BSS || kind == CF_OSEC_TLS) {
            sec_kind[i] = (uint8_t)kind;
            if (kind == CF_OSEC_TLS) sec_tbss[i] = type == 8u ? 1 : 0;
        }
    }
    if (sym_sec < 0 || str_sec < 0) {
        fprintf(stderr, "cfabric: '%s' has no .symtab/.strtab sections\n", path);
        free(sec_kind); free(sec_tbss); free(sec_base); free(file); return 1;
    }
    /* Copy allocatable input sections into the aggregate, preserving each
     * section's alignment and mapping every input shndx to its output offset. */
    for (uint32_t i = 1; i < shnum; i++) {
        (void)X64_SH(i);
        uint64_t off64 = x64rd64(X64_SH(i) + 24);
        uint64_t size64 = x64rd64(X64_SH(i) + 32);
        uint64_t align = x64rd64(X64_SH(i) + 48);
        uint32_t shtype = x64rd32(X64_SH(i) + 4);
        if (size64 > UINT32_MAX || (shtype != 8u && off64 + size64 > fsize)) {
            fprintf(stderr, "cfabric: truncated ELF object '%s'\n", path);
            free(sec_kind); free(sec_base); free(file); return 1;
        }
        if (shtype == 8u &&
            (size64 > UINT32_MAX - agg->code_len ||
             size64 > UINT32_MAX - agg->str_len ||
             size64 > UINT32_MAX - agg->tdata_len ||
             size64 > UINT32_MAX - agg->data_len ||
             size64 > UINT32_MAX - agg->tbss_size)) {
            fprintf(stderr, "cfabric: NOBITS section too large in '%s'\n", path);
            free(sec_kind); free(sec_base); free(file); return 1;
        }
        uint32_t size = (uint32_t)size64;
        if (sec_kind[i] == CF_OSEC_TEXT) {
            uint32_t sa = x64_obj_align_norm(align);
            if (sa > agg->code_align) agg->code_align = sa;
            uint32_t at = x64_obj_align(agg->code_len, align);
            uint8_t z[16] = {0};
            if (at > agg->code_len)
                x64append(&agg->code, &agg->code_len, &agg->code_cap, z, at - agg->code_len);
            sec_base[i] = agg->code_len;
            if (size && shtype != 8u) x64append(&agg->code, &agg->code_len, &agg->code_cap,
                                                file + (size_t)off64, size);
            else for (uint32_t left = size; left > 0; ) {
                uint32_t n = left > 16u ? 16u : left;
                x64append(&agg->code, &agg->code_len, &agg->code_cap, z, n);
                left -= n;
            }
        } else if (sec_kind[i] == CF_OSEC_RO) {
            uint32_t sa = x64_obj_align_norm(align);
            if (sa > agg->str_align) agg->str_align = sa;
            uint32_t at = x64_obj_align(agg->str_len, align);
            uint8_t z[16] = {0};
            if (at > agg->str_len)
                x64append(&agg->str, &agg->str_len, &agg->str_cap, z, at - agg->str_len);
            sec_base[i] = agg->str_len;
            if (size && shtype != 8u) x64append(&agg->str, &agg->str_len, &agg->str_cap,
                                                file + (size_t)off64, size);
            else for (uint32_t left = size; left > 0; ) {
                uint32_t n = left > 16u ? 16u : left;
                x64append(&agg->str, &agg->str_len, &agg->str_cap, z, n);
                left -= n;
            }
        } else if (sec_kind[i] == CF_OSEC_TLS) {
            uint32_t talign = 1;
            while (talign < align && talign < (1u << 20)) talign <<= 1;
            if (talign > agg->tls_align) agg->tls_align = talign;
            if (sec_tbss[i]) {
                uint32_t at = x64_obj_align(agg->tbss_size, talign);
                sec_base[i] = at;
                agg->tbss_size = at + size;
            } else {
                uint32_t at = x64_obj_align(agg->tdata_len, talign);
                uint8_t z[16] = {0};
                while (agg->tdata_len < at) {
                    uint32_t n = at - agg->tdata_len > 16 ? 16u : at - agg->tdata_len;
                    x64append(&agg->tdata, &agg->tdata_len, &agg->tdata_cap, z, n);
                }
                sec_base[i] = agg->tdata_len;
                if (size && shtype != 8u) x64append(&agg->tdata, &agg->tdata_len, &agg->tdata_cap,
                                                    file + (size_t)off64, size);
                else for (uint32_t left = size; left > 0; ) {
                    uint32_t n = left > 16u ? 16u : left;
                    x64append(&agg->tdata, &agg->tdata_len, &agg->tdata_cap, z, n);
                    left -= n;
                }
            }
        } else if (sec_kind[i] == CF_OSEC_DATA || sec_kind[i] == CF_OSEC_BSS) {
            uint32_t at = x64_obj_align(agg->data_len, align);
            uint8_t z[16] = {0};
            if (at > agg->data_len)
                x64append(&agg->data, &agg->data_len, &agg->data_cap, z, at - agg->data_len);
            sec_base[i] = agg->data_len;
            if (sec_kind[i] == CF_OSEC_DATA && size && shtype != 8u)
                x64append(&agg->data, &agg->data_len, &agg->data_cap,
                          file + (size_t)off64, size);
            else if (size) {
                for (uint32_t left = size; left > 0; ) {
                    uint32_t n = left > 16u ? 16u : left;
                    x64append(&agg->data, &agg->data_len, &agg->data_cap, z, n);
                    left -= n;
                }
            }
        } else {
            sec_base[i] = UINT32_MAX;
        }
    }
    uint32_t sym_off = (uint32_t)x64rd64(X64_SH(sym_sec) + 24);
    uint64_t sym_size64 = x64rd64(X64_SH(sym_sec) + 32);
    uint32_t str_off = (uint32_t)x64rd64(X64_SH(str_sec) + 24);
    uint64_t str_size64 = x64rd64(X64_SH(str_sec) + 32);
    if ((uint64_t)sym_off + sym_size64 > fsize || (uint64_t)str_off + str_size64 > fsize ||
        sym_size64 % 24u != 0 || str_size64 > UINT32_MAX) {
        fprintf(stderr, "cfabric: malformed ELF symbol table in '%s'\n", path);
        free(sec_kind); free(sec_base); free(file); return 1;
    }
    uint32_t sym_size = (uint32_t)sym_size64, str_size = (uint32_t)str_size64;
    uint32_t sym_count = sym_size / 24u;
    X64ObjSym *objs = calloc(sym_count ? sym_count : 1, sizeof(*objs));
    uint32_t *sym_agg = malloc((sym_count ? sym_count : 1) * sizeof(*sym_agg));
    if (!objs || !sym_agg) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < sym_count; i++) sym_agg[i] = UINT32_MAX;
    for (uint32_t i = 0; i < sym_count; i++) {
        const uint8_t *se = file + sym_off + (uint64_t)i * 24u;
        uint32_t st_name = x64rd32(se + 0);
        uint8_t info = se[4];
        uint16_t shndx = x64rd16(se + 6);
        uint64_t value = x64rd64(se + 8);
        uint64_t st_size = x64rd64(se + 16);
        uint32_t stype = info & 0xf;
        const char *name = st_name < str_size ? (const char *)(file + str_off + st_name) : "";
        objs[i].name = name;
        objs[i].is_var = stype == 1 || stype == 6;
        objs[i].is_global = (info >> 4) != 0;
        objs[i].size = st_size > UINT32_MAX ? UINT32_MAX : (uint32_t)st_size;
        objs[i].space = 4;
        if (shndx == 0) {
            objs[i].space = 3;
        } else if (shndx < shnum && sec_kind[shndx]) {
            int kind = sec_kind[shndx];
            if (kind == CF_OSEC_TEXT) {
                objs[i].space = 0; objs[i].is_code = 1;
                objs[i].off = sec_base[shndx] + (uint32_t)value;
            } else if (kind == CF_OSEC_RO) {
                objs[i].space = 2; objs[i].off = sec_base[shndx] + (uint32_t)value;
            } else if (kind == CF_OSEC_DATA || kind == CF_OSEC_BSS) {
                objs[i].space = 1; objs[i].off = sec_base[shndx] + (uint32_t)value;
            } else if (kind == CF_OSEC_TLS) {
                objs[i].is_tls = 1;
                objs[i].is_var = 1;
                objs[i].is_tbss = sec_tbss[shndx];
                objs[i].space = sec_tbss[shndx] ? 6 : 5;
                objs[i].off = sec_base[shndx] + (uint32_t)value;
            }
        }
        if (objs[i].space != 4 && shndx != 0 && !objs[i].is_global && stype == 3)
            objs[i].space = 4; /* SECTION symbol via section map */
        if (objs[i].is_tls && shndx != 0 && stype != 3) {
            X64Sym s;
            memset(&s, 0, sizeof(s));
            if (objs[i].is_global && objs[i].name[0]) {
                s.name = x64strdup(objs[i].name);
            } else {
                char local[64];
                snprintf(local, sizeof(local), "cf.local.tls.%u.%u", agg->nsym, i);
                s.name = x64strdup(local);
            }
            s.is_static = objs[i].is_global ? 0 : 1;
            s.is_export = (objs[i].is_global && objs[i].name[0]) ? 1 : 0;
            s.is_tls = 1;
            if ((se[5] & 3) == STV_HIDDEN || (se[5] & 3) == STV_INTERNAL)
                s.is_export = 0;
            s.is_tbss = objs[i].is_tbss;
            s.offset = objs[i].off;
            s.size = objs[i].size;
            sym_agg[i] = agg->nsym;
            agg->sym = x64grow(agg->sym, &agg->sym_cap, agg->nsym + 1, sizeof(*agg->sym));
            agg->sym[agg->nsym++] = s;
        }
        if (shndx != 0 && shndx < shnum && objs[i].is_global && objs[i].name[0] &&
            !objs[i].is_tls &&
            (objs[i].space == 0 || (objs[i].space == 1 && sec_kind[shndx] != CF_OSEC_TLS))) {
            X64Sym s;
            memset(&s, 0, sizeof(s));
            s.name = x64strdup(objs[i].name);
            s.is_code = objs[i].is_code;
            s.is_static = 0;
            s.is_export = (se[5] & 3) != STV_HIDDEN && (se[5] & 3) != STV_INTERNAL;
            s.offset = objs[i].off;
            agg->sym = x64grow(agg->sym, &agg->sym_cap, agg->nsym + 1, sizeof(*agg->sym));
            agg->sym[agg->nsym++] = s;
            if (objs[i].space == 0 && !strcmp(objs[i].name, "main")) {
                agg->main_off = objs[i].off;
                agg->has_main = true;
            }
        }
    }
    /* Walk every RELA section whose target section was accepted above. */
    for (uint32_t rs = 0; rs < shnum; rs++) {
        if (x64rd32(X64_SH(rs) + 4) != 4u) continue; /* SHT_RELA */
        uint32_t tgt = x64rd32(X64_SH(rs) + 44);
        if (tgt >= shnum) continue;
        uint8_t kind = sec_kind[tgt];
        if (kind == CF_OSEC_TLS && x64rd64(X64_SH(rs) + 32)) {
            fprintf(stderr, "cfabric: unsupported relocation in x86-64 TLS template in '%s'\n", path);
            free(sec_kind); free(sec_tbss); free(sec_base); free(objs); free(sym_agg); free(file);
            return 1;
        }
        if (kind != CF_OSEC_TEXT && kind != CF_OSEC_DATA && kind != CF_OSEC_BSS) continue;
        uint32_t roff = (uint32_t)x64rd64(X64_SH(rs) + 24);
        uint64_t rsize64 = x64rd64(X64_SH(rs) + 32);
        if ((uint64_t)roff + rsize64 > fsize || rsize64 > UINT32_MAX) {
            fprintf(stderr, "cfabric: malformed relocation section in '%s'\n", path);
            free(sec_kind); free(sec_base); free(objs); free(file); return 1;
        }
        uint32_t rsize = (uint32_t)rsize64;
        for (uint32_t off = 0; off + 24 <= rsize; off += 24) {
            const uint8_t *re = file + roff + off;
            uint64_t r_offset = x64rd64(re + 0);
            uint64_t r_info = x64rd64(re + 8);
            int64_t r_addend = (int64_t)x64rd64(re + 16);
            uint32_t symidx = (uint32_t)(r_info >> 32);
            uint32_t type = (uint32_t)r_info;
            if (symidx >= sym_count) {
                fprintf(stderr, "cfabric: bad relocation symbol in '%s'\n", path);
                free(sec_kind); free(sec_base); free(objs); free(file); return 1;
            }
            X64ObjSym *os = &objs[symidx];
            const uint8_t *se = file + sym_off + (uint64_t)symidx * 24u;
            uint16_t shndx = x64rd16(se + 6);
            uint64_t st_value = x64rd64(se + 8);
            if (kind == CF_OSEC_TEXT &&
                (type == R_X86_64_GOTTPOFF || type == R_X86_64_TLSGD ||
                 type == R_X86_64_GOTPC32_TLSDESC)) {
                if (type == R_X86_64_GOTPC32_TLSDESC &&
                    g_cf.target_os == CF_OS_OPENBSD) {
                    fprintf(stderr, "cfabric: TLSDESC is not supported for OpenBSD ('%s')\n", path);
                    free(sec_kind); free(sec_tbss); free(sec_base); free(objs);
                    free(sym_agg); free(file); return 1;
                }
                if (r_offset < 3 || sec_base[tgt] + (uint32_t)r_offset - 3u + 7u > agg->code_len) {
                    fprintf(stderr, "cfabric: bad TLS text relocation in '%s'\n", path);
                    free(sec_kind); free(sec_tbss); free(sec_base); free(objs);
                    free(sym_agg); free(file); return 1;
                }
                X64Ref ref;
                memset(&ref, 0, sizeof(ref));
                ref.off = sec_base[tgt] + (uint32_t)r_offset - 3u;
                ref.tls = type == R_X86_64_TLSGD ? 2 :
                          (type == R_X86_64_GOTPC32_TLSDESC ? 3 : 1);
                if (shndx == 0 && !strcmp(os->name, "_TLS_MODULE_BASE_")) {
                    ref.space = 4;
                    ref.target = x64_agg_module_base(agg);
                } else if (shndx == 0) {
                    ref.space = 3;
                    ref.name = x64strdup(os->name);
                    ref.is_var = 1;
                } else if (shndx < shnum && sec_kind[shndx] == CF_OSEC_TLS &&
                           sym_agg[symidx] != UINT32_MAX) {
                    ref.space = 4;
                    ref.target = sym_agg[symidx];
                } else {
                    fprintf(stderr, "cfabric: unsupported TLS relocation symbol '%s' in '%s'\n",
                            os->name, path);
                    free(sec_kind); free(sec_tbss); free(sec_base); free(objs);
                    free(sym_agg); free(file); return 1;
                }
                agg->refs = x64grow(agg->refs, &agg->ref_cap, agg->nref + 1, sizeof(*agg->refs));
                agg->refs[agg->nref++] = ref;
                continue;
            }
            if (kind == CF_OSEC_TEXT && type == R_X86_64_DTPOFF32) {
                if (g_cf.target_os == CF_OS_OPENBSD) {
                    fprintf(stderr, "cfabric: TLS DTPOFF32 is not supported for OpenBSD ('%s')\n", path);
                    free(sec_kind); free(sec_tbss); free(sec_base); free(objs);
                    free(sym_agg); free(file); return 1;
                }
                if (sec_base[tgt] == UINT32_MAX ||
                    sec_base[tgt] + (uint32_t)r_offset + 4u > agg->code_len) {
                    fprintf(stderr, "cfabric: bad TLS DTPOFF32 relocation in '%s'\n", path);
                    free(sec_kind); free(sec_tbss); free(sec_base); free(objs);
                    free(sym_agg); free(file); return 1;
                }
                uint32_t target;
                if (shndx == 0 && !strcmp(os->name, "_TLS_MODULE_BASE_")) {
                    target = x64_agg_module_base(agg);
                } else if (shndx < shnum && sec_kind[shndx] == CF_OSEC_TLS &&
                           sym_agg[symidx] != UINT32_MAX) {
                    target = sym_agg[symidx];
                } else {
                    fprintf(stderr, "cfabric: unsupported TLS DTPOFF32 symbol '%s' in '%s'\n",
                            os->name, path);
                    free(sec_kind); free(sec_tbss); free(sec_base); free(objs);
                    free(sym_agg); free(file); return 1;
                }
                agg->tlsoff = x64grow(agg->tlsoff, &agg->tlsoff_cap,
                                      agg->ntlsoff + 1, sizeof(*agg->tlsoff));
                agg->tlsoff[agg->ntlsoff++] = (X64TlsOff){
                    sec_base[tgt] + (uint32_t)r_offset, target, r_addend };
                continue;
            }
            if (kind == CF_OSEC_TEXT && type == R_X86_64_TLSDESC_CALL)
                continue; /* marker on call *(%rax); the descriptor is already loaded */
            if (kind == CF_OSEC_TEXT && type == 1) {
                /* R_X86_64_64: a link-time absolute address in an imm64. */
                if (sec_base[tgt] == UINT32_MAX || r_offset > UINT32_MAX ||
                    (uint64_t)sec_base[tgt] + r_offset + 8u > agg->code_len) {
                    fprintf(stderr, "cfabric: bad absolute text relocation in '%s'\n", path);
                    free(sec_kind); free(sec_base); free(objs); free(file); return 1;
                }
                X64ObjSym *as = &objs[symidx];
                X64Ref ref;
                memset(&ref, 0, sizeof(ref));
                ref.off = sec_base[tgt] + (uint32_t)r_offset;
                ref.abs64 = 1;
                ref.addend = r_addend;
                if (shndx == 0) {
                    ref.space = 3;
                    ref.name = x64strdup(as->name);
                    ref.is_var = as->is_var;
                } else if (shndx < shnum && sec_kind[shndx] &&
                           (as->space == 0 || as->space == 1 || as->space == 2 ||
                            as->space == 4)) {
                    if (as->space == 4) {
                        int sk = sec_kind[shndx];
                        if (sk == CF_OSEC_TEXT) ref.space = 0;
                        else if (sk == CF_OSEC_RO) ref.space = 2;
                        else if (sk == CF_OSEC_DATA || sk == CF_OSEC_BSS) ref.space = 1;
                        else {
                            fprintf(stderr, "cfabric: unsupported absolute relocation section in '%s'\n", path);
                            free(sec_kind); free(sec_base); free(objs); free(file); return 1;
                        }
                    } else {
                        ref.space = as->space;
                    }
                    ref.target = as->off;
                } else {
                    fprintf(stderr, "cfabric: unsupported absolute relocation symbol '%s' in '%s'\n",
                            as->name, path);
                    free(sec_kind); free(sec_base); free(objs); free(file); return 1;
                }
                agg->refs = x64grow(agg->refs, &agg->ref_cap, agg->nref + 1, sizeof(*agg->refs));
                agg->refs[agg->nref++] = ref;
                continue;
            }
            if (kind == CF_OSEC_TEXT) {
                if (type != 2 && type != 4 && type != 9 && type != 41 && type != 42) {
                    fprintf(stderr, "cfabric: unsupported relocation type %u in '%s'\n", type, path);
                    free(sec_kind); free(sec_base); free(objs); free(file); return 1;
                }
                if (r_offset < 1 || sec_base[tgt] == UINT32_MAX) {
                    fprintf(stderr, "cfabric: bad text relocation in '%s'\n", path);
                    free(sec_kind); free(sec_base); free(objs); free(file); return 1;
                }
                bool call = type == 4 &&
                    (sec_base[tgt] + (uint32_t)r_offset < agg->code_len) &&
                    agg->code[sec_base[tgt] + (uint32_t)r_offset - 1u] == 0xE8u;
                bool jmp = type == 4 &&
                    (sec_base[tgt] + (uint32_t)r_offset < agg->code_len) &&
                    agg->code[sec_base[tgt] + (uint32_t)r_offset - 1u] == 0xE9u;
                if (type == 2 && sec_base[tgt] + (uint32_t)r_offset < agg->code_len) {
                    uint8_t op = agg->code[sec_base[tgt] + (uint32_t)r_offset - 1u];
                    if (op == 0xE8u) call = true;
                    else if (op == 0xE9u) jmp = true;
                }
                bool raw = !call && !jmp && (type == 2 || type == 4);
                uint32_t ref_off;
                if (call || jmp) {
                    if (r_offset < 1) {
                        fprintf(stderr, "cfabric: bad call relocation in '%s'\n", path);
                        free(sec_kind); free(sec_base); free(objs); free(file); return 1;
                    }
                    ref_off = sec_base[tgt] + (uint32_t)r_offset - 1u;
                    if (ref_off + 5u > agg->code_len) {
                        fprintf(stderr, "cfabric: bad call relocation in '%s'\n", path);
                        free(sec_kind); free(sec_base); free(objs); free(file); return 1;
                    }
                } else if (raw) {
                    ref_off = sec_base[tgt] + (uint32_t)r_offset;
                    if (ref_off + 4u > agg->code_len) {
                        fprintf(stderr, "cfabric: bad PC-relative relocation in '%s'\n", path);
                        free(sec_kind); free(sec_base); free(objs); free(file); return 1;
                    }
                } else {
                    if (r_offset < 3 || sec_base[tgt] + (uint32_t)r_offset - 3u + 7u > agg->code_len) {
                        fprintf(stderr, "cfabric: bad text relocation in '%s'\n", path);
                        free(sec_kind); free(sec_base); free(objs); free(file); return 1;
                    }
                    ref_off = sec_base[tgt] + (uint32_t)r_offset - 3u;
                }
                X64Ref ref;
                memset(&ref, 0, sizeof(ref));
                ref.off = ref_off;
                ref.call = (uint8_t)(call ? 1 : 0);
                ref.jmp = (uint8_t)(jmp ? 1 : 0);
                ref.raw = (uint8_t)(raw ? 1 : 0);
                if (shndx == 0) {
                    ref.space = 3;
                    ref.name = x64strdup(os->name);
                    ref.is_var = os->is_var;
                } else if (shndx < shnum && sec_kind[shndx]) {
                    if (os->space == 4) {
                        int sk = sec_kind[shndx];
                        if (sk == CF_OSEC_TEXT) ref.space = 0;
                        else if (sk == CF_OSEC_DATA || sk == CF_OSEC_BSS) ref.space = 1;
                        else if (sk == CF_OSEC_RO) ref.space = 2;
                        uint32_t ntarget = sec_base[shndx] + (uint32_t)st_value;
                        ref.target = (uint32_t)((int64_t)ntarget + r_addend + 4);
                    } else {
                        ref.space = os->space;
                        ref.target = (uint32_t)((int64_t)os->off + r_addend + 4);
                    }
                } else {
                    fprintf(stderr, "cfabric: unsupported text relocation symbol '%s' in '%s'\n",
                            os->name, path);
                    free(sec_kind); free(sec_base); free(objs); free(file); return 1;
                }
                agg->refs = x64grow(agg->refs, &agg->ref_cap, agg->nref + 1, sizeof(*agg->refs));
                agg->refs[agg->nref++] = ref;
            } else {
                if (type != 1 && type != 10 && type != 11) {
                    fprintf(stderr, "cfabric: unsupported data relocation type %u in '%s'\n", type, path);
                    free(sec_kind); free(sec_base); free(objs); free(file); return 1;
                }
                uint32_t width = type == 1 ? 8u : 4u;
                if (r_offset + width > (uint64_t)agg->data_len) {
                    fprintf(stderr, "cfabric: data relocation out of range in '%s'\n", path);
                    free(sec_kind); free(sec_base); free(objs); free(file); return 1;
                }
                X64Ptr p;
                memset(&p, 0, sizeof(p));
                p.off = sec_base[tgt] + (uint32_t)r_offset;
                p.width = (uint8_t)width;
                if (shndx == 0) {
                    p.space = 3;
                    p.name = x64strdup(os->name);
                    p.is_var = os->is_var;
                } else if (shndx < shnum && sec_kind[shndx]) {
                    if (os->space == 4) {
                        int sk = sec_kind[shndx];
                        if (sk == CF_OSEC_TEXT) p.space = 0;
                        else if (sk == CF_OSEC_DATA || sk == CF_OSEC_BSS) p.space = 1;
                        else if (sk == CF_OSEC_RO) p.space = 2;
                        p.target = sec_base[shndx] + (uint32_t)st_value;
                    } else {
                        p.space = os->space;
                        p.target = os->off;
                    }
                } else {
                    fprintf(stderr, "cfabric: unsupported data relocation symbol '%s' in '%s'\n",
                            os->name, path);
                    free(sec_kind); free(sec_base); free(objs); free(file); return 1;
                }
                if (r_addend == 0 && width == 8 && p.space != 3) {
                    uint64_t field = x64rd64(file + (size_t)(x64rd64(X64_SH(tgt) + 24) + r_offset));
                    if (field) r_addend = (int64_t)field;
                }
                p.addend = r_addend;
                agg->ptr = x64grow(agg->ptr, &agg->ptr_cap, agg->nptr + 1, sizeof(*agg->ptr));
                agg->ptr[agg->nptr++] = p;
            }
        }
    }
    /* Harvest .init_array/.preinit_array entries into the aggregate init
     * list the synthesized entry calls before main (the same list
     * CFabric-compiled units feed). Entries are the pointer relocations
     * recorded above: defined code targets resolve now, extern targets
     * are deferred and resolved against the final symbol table. */
    for (uint32_t i = 1; i < shnum; i++) {
        const char *name = x64_obj_shname(file, shoff, shentsize, i, shstr_off, shstr_size);
        if (strcmp(name, ".init_array") && strcmp(name, ".preinit_array")) continue;
        if (sec_base[i] == UINT32_MAX) continue;
        uint64_t sz64 = x64rd64(X64_SH(i) + 32);
        if (sz64 > UINT32_MAX) continue;
        for (uint32_t off = 0; off + 8 <= (uint32_t)sz64; off += 8) {
            uint32_t doff = sec_base[i] + off;
            for (uint32_t pi = agg->nptr; pi-- > 0;) {
                X64Ptr *p = &agg->ptr[pi];
                if (p->off != doff || p->width != 8) continue;
                if (p->space == 0) {
                    uint32_t code_off = p->target + (uint32_t)p->addend;
                    if (code_off < agg->code_len) {
                        agg->inits = x64grow(agg->inits, &agg->init_cap, agg->ninits + 1, sizeof(*agg->inits));
                        agg->inits[agg->ninits++] = code_off;
                    }
                } else if (p->space == 3 && p->name[0]) {
                    agg->init_ext = x64grow(agg->init_ext, &agg->init_ext_cap, agg->ninit_ext + 1, sizeof(*agg->init_ext));
                    agg->init_ext[agg->ninit_ext++] = x64strdup(p->name);
                }
                break;
            }
        }
    }
    #undef X64_SH
    free(sec_kind); free(sec_tbss); free(sec_base); free(objs); free(sym_agg); free(file);
    return 0;
}

/* --- GCC __cpu_model synthesis -------------------------------------------
 * Objects compiled with GCC/Clang that use __builtin_cpu_supports()
 * reference the compiler-runtime globals __cpu_model and
 * __cpu_features2 (plus __cpu_indicator_init for __builtin_cpu_init).
 * A normal GCC link satisfies them from libgcc's cpuinfo.o; this
 * linker does not pull libgcc, so they would become unresolved dynamic
 * imports and fail at load time. This linker only produces native
 * x86-64 images, so the linker process can probe the host CPU itself
 * and bake equivalent feature words into the image at link time:
 * __cpu_model word 0 at offset 12 and the __cpu_features2 array, using
 * the same bit assignments libgcc uses (verified against GCC 14
 * codegen). __cpu_indicator_init becomes a plain ret: the baked words
 * need no runtime initialization. Opt out with CF_NO_CPU_MODEL=1 or
 * CF_X64_CPU=baseline. Type/vendor fields stay zero, so
 * __builtin_cpu_is() reports unknown; only supports() is faithful.
 * A few features libgcc enables from its AMD family/model table
 * rather than CPUID bits (e.g. RDPID and AVX512VPOPCNTDQ on Zen 4,
 * whose CPUID bits read zero) stay clear here: a false negative is
 * the safe direction for feature probes. */
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
static void x64_host_cpu_feats(uint32_t model[4], uint32_t f2[16]) {
    memset(model, 0, 4 * sizeof(*model));
    memset(f2, 0, 16 * sizeof(*f2));
    unsigned eax, ebx, ecx, edx;
    unsigned lo = 0, hi = 0;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1u), "c"(0u));
    unsigned e1cx = ecx, e1dx = edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7u), "c"(0u));
    unsigned e7bx = ebx, e7cx = ecx, e7dx = edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7u), "c"(1u));
    unsigned e71ax = eax;
    unsigned eDax = 0;
    if (((e1cx >> 26) & 1u) && ((e1cx >> 27) & 1u)) {
        __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0xDu), "c"(0u));
        eDax = eax;
        __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0u));
    }
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0x80000001u), "c"(0u));
    unsigned e8cx = ecx;
    (void)hi;
    int osxsave = (e1cx >> 27) & 1u;
    int avx_ok = osxsave && ((e1cx >> 28) & 1u) && (lo & 6u) == 6u;
    int avx512_ok = avx_ok && (lo & 0xe6u) == 0xe6u;
    uint32_t w = 0;
    if ((e1dx >> 15) & 1u) w |= 1u << 0;              /* cmov */
    if ((e1dx >> 23) & 1u) w |= 1u << 1;              /* mmx */
    if ((e1cx >> 23) & 1u) w |= 1u << 2;              /* popcnt */
    if ((e1dx >> 25) & 1u) w |= 1u << 3;              /* sse */
    if ((e1dx >> 26) & 1u) w |= 1u << 4;              /* sse2 */
    if (e1cx & 1u) w |= 1u << 5;                      /* sse3 */
    if ((e1cx >> 9) & 1u) w |= 1u << 6;               /* ssse3 */
    if ((e1cx >> 19) & 1u) w |= 1u << 7;              /* sse4.1 */
    if ((e1cx >> 20) & 1u) w |= 1u << 8;              /* sse4.2 */
    if (avx_ok) w |= 1u << 9;                         /* avx */
    if (avx_ok && ((e7bx >> 5) & 1u)) w |= 1u << 10;  /* avx2 */
    if ((e8cx >> 6) & 1u) w |= 1u << 11;              /* sse4a */
    if (osxsave && ((e1cx >> 12) & 1u)) w |= 1u << 14; /* fma */
    if (avx512_ok && ((e7bx >> 16) & 1u)) w |= 1u << 15; /* avx512f */
    if ((e7bx >> 3) & 1u) w |= 1u << 16;              /* bmi */
    if ((e7bx >> 8) & 1u) w |= 1u << 17;              /* bmi2 */
    if ((e1cx >> 25) & 1u) w |= 1u << 18;             /* aes */
    if ((e1cx >> 1) & 1u) w |= 1u << 19;              /* pclmul */
    if (avx512_ok && ((e7bx >> 31) & 1u)) w |= 1u << 20; /* avx512vl */
    if (avx512_ok && ((e7bx >> 30) & 1u)) w |= 1u << 21; /* avx512bw */
    if (avx512_ok && ((e7bx >> 17) & 1u)) w |= 1u << 22; /* avx512dq */
    if (avx512_ok && ((e7bx >> 28) & 1u)) w |= 1u << 23; /* avx512cd */
    if (avx512_ok && ((e7bx >> 1) & 1u)) w |= 1u << 26;  /* avx512vbmi */
    if (avx512_ok && ((e7bx >> 14) & 1u)) w |= 1u << 30; /* avx512vpopcntdq */
    if (avx512_ok && ((e7cx >> 6) & 1u)) w |= 1u << 31;  /* avx512vbmi2 */
    model[0] = w;
    uint32_t v = 0;
    if ((e7cx >> 8) & 1u) v |= 1u << 0;               /* gfni */
    if ((e7cx >> 10) & 1u) v |= 1u << 1;              /* vpclmulqdq */
    if (avx512_ok && ((e7cx >> 11) & 1u)) v |= 1u << 2; /* avx512vnni */
    if (avx512_ok && ((e7cx >> 12) & 1u)) v |= 1u << 3; /* avx512bitalg */
    if (avx512_ok && ((e71ax >> 5) & 1u)) v |= 1u << 4; /* avx512bf16 */
    if (avx512_ok && ((e7dx >> 8) & 1u)) v |= 1u << 5;  /* avx512vp2intersect */
    if ((e7cx >> 25) & 1u) v |= 1u << 10;             /* cldemote */
    if ((e7cx >> 29) & 1u) v |= 1u << 16;             /* enqcmd */
    if (osxsave && ((lo & 2u) != 0) && ((e1cx >> 29) & 1u)) v |= 1u << 17; /* f16c */
    if ((e8cx >> 5) & 1u) v |= 1u << 25;              /* lzcnt */
    if ((e1cx >> 22) & 1u) v |= 1u << 26;             /* movbe */
    if ((e7cx >> 28) & 1u) v |= 1u << 27;             /* movdir64b */
    if ((e7cx >> 27) & 1u) v |= 1u << 28;             /* movdiri */
    if (osxsave) v |= 1u << 30;                       /* osxsave */
    f2[0] = v;
    uint32_t v1 = 0;
    if ((e7bx >> 22) & 1u) v1 |= 1u << 4;             /* rdpid */
    if ((e1cx >> 30) & 1u) v1 |= 1u << 5;             /* rdrnd */
    if ((e7bx >> 18) & 1u) v1 |= 1u << 6;             /* rdseed */
    if ((e7bx >> 29) & 1u) v1 |= 1u << 10;            /* sha */
    if (avx_ok && ((e7cx >> 9) & 1u)) v1 |= 1u << 14; /* vaes */
    if ((e1cx >> 26) & 1u) v1 |= 1u << 17;            /* xsave */
    if (eDax & 2u) v1 |= 1u << 18;                    /* xsavec */
    if (eDax & 1u) v1 |= 1u << 19;                    /* xsaveopt */
    /* xsaves: leafD.0 EAX bit3 on Intel; AMD Zen3+ reports it absent
     * there while libgcc enables it by family, so also accept the
     * xsaveopt+xsavec+xgetbvecx combination those parts report. */
    if ((eDax & 8u) || ((eDax & 7u) == 7u && ((e1cx >> 26) & 1u))) v1 |= 1u << 20;
    if ((e7dx >> 24) & 1u) v1 |= 1u << 21;            /* amx-tile */
    if ((e7dx >> 25) & 1u) v1 |= 1u << 22;            /* amx-int8 */
    if ((e7dx >> 22) & 1u) v1 |= 1u << 23;            /* amx-bf16 */
    if ((e71ax >> 4) & 1u) v1 |= 1u << 29;            /* avxvnni */
    f2[1] = v1;
}
#else
static void x64_host_cpu_feats(uint32_t model[4], uint32_t f2[16]) {
    memset(model, 0, 4 * sizeof(*model));
    memset(f2, 0, 16 * sizeof(*f2));
}
#endif

static void x64_agg_add_sym(X64Agg *agg, const char *name, uint8_t is_code,
                            uint32_t offset, uint32_t size) {
    X64Sym s;
    memset(&s, 0, sizeof(s));
    s.name = x64strdup(name);
    s.is_code = is_code;
    s.is_export = 1;
    s.offset = offset;
    s.size = size;
    agg->sym = x64grow(agg->sym, &agg->sym_cap, agg->nsym + 1, sizeof(*agg->sym));
    agg->sym[agg->nsym++] = s;
}

static bool x64_agg_defined(X64Agg *agg, const char *name) {
    for (uint32_t i = 0; i < agg->nsym; i++)
        if (!agg->sym[i].is_static && !strcmp(agg->sym[i].name, name)) return true;
    return false;
}

static void x64_synth_cpu_model(X64Agg *agg) {
    static const char *const names[3] = {
        "__cpu_model", "__cpu_features2", "__cpu_indicator_init" };
    bool need[3] = {false, false, false};
    const char *cpu = cf_safe_getenv("CF_X64_CPU");
    if (cf_safe_getenv("CF_NO_CPU_MODEL")) return;
    if (cpu && !strcmp(cpu, "baseline")) return;
    for (uint32_t i = 0; i < agg->nref; i++)
        if (agg->refs[i].space == 3 && agg->refs[i].name)
            for (int k = 0; k < 3; k++)
                if (!strcmp(agg->refs[i].name, names[k])) need[k] = true;
    for (uint32_t i = 0; i < agg->nptr; i++)
        if (agg->ptr[i].space == 3 && agg->ptr[i].name)
            for (int k = 0; k < 3; k++)
                if (!strcmp(agg->ptr[i].name, names[k])) need[k] = true;
    for (int k = 0; k < 3; k++)
        if (need[k] && x64_agg_defined(agg, names[k])) need[k] = false;
    if (!need[0] && !need[1] && !need[2]) return;
    uint32_t model[4], f2[16];
    x64_host_cpu_feats(model, f2);
    uint8_t z[32] = {0};
    /* __cpu_model: 12 header bytes (left zero) + feature words. */
    uint32_t model_off = 0, f2_off = 0;
    if (need[0]) {
        uint32_t at = x64_obj_align(agg->data_len, 32);
        if (at > agg->data_len) x64append(&agg->data, &agg->data_len, &agg->data_cap, z, at - agg->data_len);
        model_off = agg->data_len;
        uint8_t blob[128];
        memset(blob, 0, sizeof(blob));
        memcpy(blob + 12, model, sizeof(model));
        x64_agg_add_sym(agg, names[0], 0, model_off, (uint32_t)sizeof(blob));
        x64append(&agg->data, &agg->data_len, &agg->data_cap, blob, (uint32_t)sizeof(blob));
    }
    (void)model_off;
    if (need[1]) {
        uint32_t at = x64_obj_align(agg->data_len, 32);
        if (at > agg->data_len) x64append(&agg->data, &agg->data_len, &agg->data_cap, z, at - agg->data_len);
        f2_off = agg->data_len;
        uint8_t blob[64];
        memset(blob, 0, sizeof(blob));
        memcpy(blob, f2, sizeof(f2));
        x64_agg_add_sym(agg, names[1], 0, f2_off, (uint32_t)sizeof(blob));
        x64append(&agg->data, &agg->data_len, &agg->data_cap, blob, (uint32_t)sizeof(blob));
    }
    if (need[2]) {
        uint32_t at = x64_obj_align(agg->code_len, 16);
        if (at > agg->code_len)
            x64append(&agg->code, &agg->code_len, &agg->code_cap, z, at - agg->code_len);
        uint32_t code_off = agg->code_len;
        uint8_t ret = 0xC3;
        x64_agg_add_sym(agg, names[2], 1, code_off, 1);
        x64append(&agg->code, &agg->code_len, &agg->code_cap, &ret, 1);
    }
}

static int x64_elf_image(X64Agg *agg, const char *path, bool shared, const char *soname) {
    if (!shared && !agg->has_main) {
        fprintf(stderr, "cfabric: --exe requires main()\n");
        return 1;
    }
    x64_synth_cpu_model(agg);
    x64_index_symbols(agg, false);
    X64Imports imports = {0};
    int cxa_atexit_idx = -1;

    /* Resolve code references and pointer initializers. */
    for (uint32_t i = 0; i < agg->nref; i++) {
        X64Ref *r = &agg->refs[i];
        if (r->tls || r->space != 3) continue;
        int sid = x64_lookup(agg, r->name);
        if (sid >= 0) {
            r->space = agg->sym[sid].is_code ? 0 : 1;
            r->target = agg->sym[sid].offset;
        } else if (!shared && g_cf.target_os == CF_OS_LINUX && !strcmp(r->name, "atexit")) {
            cxa_atexit_idx = (int)x64_import_add(&imports, "__cxa_atexit");
            r->space = 0;
            r->target = agg->code_len;
        } else {
            r->target = x64_import_add(&imports, r->name);
        }
    }
    for (uint32_t i = 0; i < agg->nptr; i++) {
        X64Ptr *p = &agg->ptr[i];
        if (p->space != 3) continue;
        int sid = x64_lookup(agg, p->name);
        if (sid >= 0) {
            p->space = agg->sym[sid].is_code ? 0 : 1;
            p->target = agg->sym[sid].offset;
        } else if (!shared && g_cf.target_os == CF_OS_LINUX && !strcmp(p->name, "atexit")) {
            cxa_atexit_idx = (int)x64_import_add(&imports, "__cxa_atexit");
            p->space = 0;
            p->target = agg->code_len;
        } else {
            fprintf(stderr, "cfabric: imported data pointer '%s' is not supported in x86-64 ELF\n",
                    p->name);
            return 1;
        }
    }
    /* Deferred .init_array entries naming extern functions: resolve
     * against the final symbol table and join the entry init list. */
    for (uint32_t i = 0; i < agg->ninit_ext; i++) {
        int sid = x64_lookup(agg, agg->init_ext[i]);
        if (sid >= 0 && agg->sym[sid].is_code) {
            agg->inits = x64grow(agg->inits, &agg->init_cap, agg->ninits + 1, sizeof(*agg->inits));
            agg->inits[agg->ninits++] = agg->sym[sid].offset;
        } else {
            fprintf(stderr, "cfabric: init_array entry '%s' is not a defined function; skipped\n",
                    agg->init_ext[i]);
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
        start_idx = (int)x64_import_add(&imports, entry_import);
        if (netbsd_entry || openbsd_entry) x64_import_add(&imports, "exit");
        if (dragonfly_entry) {
            x64_import_add(&imports, "_rtld_call_init");
            x64_import_add(&imports, "atexit");
            x64_import_add(&imports, "exit");
        }
    }
    uint32_t nimports = imports.count;
    uint32_t nvars = freebsd_entry ? 2u :
                     (netbsd_entry ? 3u : (dragonfly_entry ? 2u : 0u));
    uint32_t tls_align = agg->tls_align ? agg->tls_align : 1;
    uint32_t tbss_base = x64align(agg->tdata_len, tls_align);
    uint32_t tls_memsz = tbss_base + agg->tbss_size;
    bool has_tls = tls_memsz > 0;
    bool openbsd_exe = !shared && g_cf.target_os == CF_OS_OPENBSD;
    uint32_t openbsd_tls_offset = ((tls_memsz + tls_align - 1u) / tls_align) * tls_align;

    X64TlsLayout layout = {0};
    for (uint32_t i = 0; i < agg->nref; i++) {
        X64Ref *r = &agg->refs[i];
        if (!r->tls) continue;
        if (r->space == 3) {
            int sid = x64_lookup(agg, r->name);
            if (sid >= 0) {
                if (!agg->sym[sid].is_tls) {
                    fprintf(stderr, "cfabric: TLS reference '%s' resolves to a non-TLS symbol\n",
                            r->name);
                    x64_tls_free_layout(&layout);
                    return 1;
                }
                r->space = 4;
                r->target = (uint32_t)sid;
            }
        }
        if (r->space == 4) {
            if (r->target >= agg->nsym || !agg->sym[r->target].is_tls) {
                fprintf(stderr, "cfabric: invalid x86-64 TLS symbol reference\n");
                x64_tls_free_layout(&layout);
                return 1;
            }
            x64_tls_record(&layout, r->off, r->tls, r->target, NULL);
        } else if (r->space == 3) {
            if (openbsd_exe) {
                fprintf(stderr, "cfabric: OpenBSD executable cannot import TLS symbol '%s'\n", r->name);
                x64_tls_free_layout(&layout);
                return 1;
            }
            x64_tls_record(&layout, r->off, r->tls, 0, r->name);
        } else {
            fprintf(stderr, "cfabric: invalid x86-64 TLS reference\n");
            x64_tls_free_layout(&layout);
            return 1;
        }
    }
    uint32_t ntls_imports = layout.imports.count;
    uint32_t nexports;
    X64Export *exports = x64_exports(agg, false, &nexports);
    uint32_t *agg_dynsym = calloc(agg->nsym ? agg->nsym : 1, sizeof(*agg_dynsym));
    uint32_t *local_tls_syms = calloc(agg->nsym ? agg->nsym : 1, sizeof(*local_tls_syms));
    if (!agg_dynsym || !local_tls_syms) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < nexports; i++)
        if (exports[i].is_tls && exports[i].sym < agg->nsym)
            agg_dynsym[exports[i].sym] = 1u + nimports + i;
    uint32_t tls_local_base = 1u + nimports + nexports + nvars + ntls_imports;
    uint32_t ntls_locals = 0;
    for (uint32_t i = 0; i < agg->nsym; i++) {
        if (!agg->sym[i].is_tls || agg_dynsym[i]) continue;
        agg_dynsym[i] = tls_local_base + ntls_locals;
        local_tls_syms[ntls_locals++] = i;
    }
    uint32_t got_size = x64_tls_assign_got(&layout, nimports * 8u,
                                           1u + nimports + nexports + nvars, agg_dynsym);

    bool add_libm = false;
    for (uint32_t i = 0; i < nimports; i++)
        if (cf_elf_symbol_needs_libm(imports.names[i])) { add_libm = true; break; }
    const char *libm_name = add_libm ? cf_elf_libm_soname() : NULL;
    add_libm = libm_name != NULL;
    const char *libc_name = cf_elf_libc_soname();
    const char *soname_s = soname && *soname ? soname : "libcfabric.so";
    const char *interp_path = cf_elf_interp_path();
    uint32_t interp_size = shared ? 0 : (uint32_t)strlen(interp_path) + 1;
    
    uint32_t entry_size = shared ? 0u : 192u;
    uint32_t entry_rel = x64align(agg->code_len + (cxa_atexit_idx >= 0 ? X64_ATEXIT_SIZE : 0), 16u);
    uint32_t stubs_rel = shared ? entry_rel : x64align(entry_rel + entry_size, 16u);
    uint32_t stub_size = nimports * 6u;
    uint32_t text_size = x64align(stubs_rel + stub_size, 16u);
    uint32_t note_size = shared ? 0u : (freebsd_entry ? 72u :
                                        ((netbsd_entry || openbsd_entry) ? 24u :
                                         (dragonfly_entry ? 28u : 0u)));
    uint32_t phnum = (shared ? 4u : (note_size ? 7u : 6u)) + (has_tls ? 1u : 0u);
    uint32_t hdr_size = 64u + phnum * 56u;
    uint32_t interp_off = hdr_size;
    uint32_t note_off = x64align(interp_off + interp_size, 4);
    uint32_t text_align = agg->code_align > 16 ? agg->code_align : 16;
    uint32_t text_off = shared ? x64align(hdr_size, text_align)
                               : x64align(note_off + note_size, text_align);
    uint64_t base = shared ? 0 : X64_ELF_BASE;
    uint64_t text_va = base + text_off;
    uint64_t entry_va = text_va + entry_rel;
    uint32_t const_align = agg->str_align > 16 ? agg->str_align : 16;
    uint32_t const_off = x64align(text_off + text_size, const_align);
    uint64_t const_va = base + const_off;
    uint32_t const_size = agg->str_len;

    const char *var_names[3] = {"environ", "__progname", "__ps_strings"};
    uint32_t var_name_off[3] = {0, 0, 0};
    /* Dynamic string table. */
    uint32_t *imp_name_off = calloc(nimports ? nimports : 1, sizeof(*imp_name_off));
    uint32_t *exp_name_off = calloc(nexports ? nexports : 1, sizeof(*exp_name_off));
    uint32_t *tls_name_off = calloc(ntls_imports ? ntls_imports : 1, sizeof(*tls_name_off));
    uint32_t *local_name_off = calloc(ntls_locals ? ntls_locals : 1, sizeof(*local_name_off));
    if (!imp_name_off || !exp_name_off || !tls_name_off || !local_name_off) cf_die(0, "out of memory");
    X64Strings dynstr = {0};
    x64_string(&dynstr, "");
    uint32_t needed_off = x64_string(&dynstr, libc_name);
    uint32_t libm_needed_off = add_libm ? x64_string(&dynstr, libm_name) : 0;
    uint32_t soname_off = shared ? x64_string(&dynstr, soname_s) : 0;
    for (uint32_t i = 0; i < nimports; i++)
        imp_name_off[i] = x64_string(&dynstr, imports.names[i]);
    for (uint32_t i = 0; i < nexports; i++)
        exp_name_off[i] = x64_string(&dynstr, exports[i].name);
    for (uint32_t i = 0; i < nvars; i++)
        var_name_off[i] = x64_string(&dynstr, var_names[i]);
    for (uint32_t i = 0; i < ntls_imports; i++)
        tls_name_off[i] = x64_string(&dynstr, layout.imports.names[i]);
    for (uint32_t i = 0; i < ntls_locals; i++)
        local_name_off[i] = x64_string(&dynstr, agg->sym[local_tls_syms[i]].name);
    uint32_t dynstr_len = (uint32_t)dynstr.count;
    uint32_t dynstr_off = x64align(const_off + const_size, 8);
    uint32_t dynsym_off = x64align(dynstr_off + dynstr_len, 8);
    uint32_t nglobal_syms = nimports + nexports + nvars + ntls_imports;
    uint32_t nsyms = 1u + nglobal_syms + ntls_locals;
    uint32_t dynsym_size = nsyms * 24u;
    uint32_t nbucket = nglobal_syms ? nglobal_syms : 1u;
    uint32_t hash_off = x64align(dynsym_off + dynsym_size, 8);
    uint32_t hash_size = 8u + nbucket * 4u + nsyms * 4u;
    uint32_t rela_off = x64align(hash_off + hash_size, 8);
    uint32_t nrelative = shared ? agg->nptr : 0;
    uint32_t ntls_rela = openbsd_exe ? 0 : layout.rela_count;
    uint32_t rela_count = nimports + nrelative + ntls_rela;
    uint32_t rela_size = rela_count * 24u;
    uint32_t rx_end = x64align(rela_off + rela_size, 16);

    uint32_t data_off_file = x64align(rx_end, X64_ELF_PAGE);
    uint32_t got_off = x64align(agg->data_len, 8);
    uint32_t exvars_off = x64align(got_off + got_size, 8);
    uint32_t tls_place_align = tls_align > 8 ? tls_align : 8;
    uint32_t tls_rel = x64align(exvars_off + nvars * 8u, tls_place_align);
    uint32_t dynamic_rel = x64align(tls_rel + agg->tdata_len, 8);
    unsigned ndyn = (shared ? 11u : 10u) + (add_libm ? 1u : 0u) +
                    ((shared && layout.needs_static) ? 1u : 0u);
    uint32_t dynamic_size = ndyn * 16u;
    uint32_t rw_file_size = dynamic_rel + dynamic_size;
    uint32_t rw_used = rw_file_size;
    if (tls_rel + tls_memsz > rw_used) rw_used = tls_rel + tls_memsz;
    uint32_t rw_memsz = x64align(rw_used, X64_ELF_PAGE);
    uint64_t rw_va = base + data_off_file;
    uint64_t data_va = rw_va;
    uint64_t got_va = rw_va + got_off;
    uint64_t exvars_va = rw_va + exvars_off;
    uint64_t tls_va = rw_va + tls_rel;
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
    if (agg->tdata_len) memcpy(file + data_off_file + tls_rel, agg->tdata, agg->tdata_len);
    memcpy(file + dynstr_off, dynstr.data, dynstr_len);
    for (uint32_t i = 0; i < nvars; i++) {
        uint64_t initv = (i == 1u) ? dynstr_va : 0u;
        x64put64(file + data_off_file + exvars_off + i * 8u, initv);
    }
    uint64_t stubs_va = text_va + stubs_rel;
    if (cxa_atexit_idx >= 0)
        x64_elf_atexit(file + text_off, agg->code_len, stubs_rel + (uint32_t)cxa_atexit_idx * 6u);
    for (uint32_t i = 0; i < nimports; i++) {
        uint8_t *st = file + text_off + stubs_rel + (size_t)i * 6u;
        uint64_t slot_va = got_va + (uint64_t)i * 8u;
        st[0] = 0xFF; st[1] = 0x25;
        x64put32(st + 2, (uint32_t)(slot_va - (stubs_va + (uint64_t)i * 6u + 6u)));
    }

    /* Patch object-mode RIP-relative placeholders and direct calls. */
    for (uint32_t i = 0; i < agg->nref; i++) {
        X64Ref *r = &agg->refs[i];
        if (r->tls) continue;
        if (r->abs64) {
            if (shared) {
                fprintf(stderr, "cfabric: absolute reference in shared x86-64 ELF is not supported\n");
                return 1;
            }
            if (r->off > agg->code_len || 8u > agg->code_len - r->off) continue;
            uint64_t target_va;
            if (r->space == 0) target_va = text_va + r->target;
            else if (r->space == 1) target_va = data_va + r->target;
            else if (r->space == 2) target_va = const_va + r->target;
            else {
                fprintf(stderr, "cfabric: absolute extern reference '%s' is not supported in x86-64 ELF\n",
                        r->name ? r->name : "?");
                return 1;
            }
            x64put64(file + text_off + r->off, target_va + (uint64_t)r->addend);
            continue;
        }
        if (r->raw) {
            if (r->off + 4 > agg->code_len) continue;
            uint64_t target_va;
            if (r->space == 0) target_va = text_va + r->target;
            else if (r->space == 1) target_va = data_va + r->target;
            else if (r->space == 2) target_va = const_va + r->target;
            else return 1;
            int64_t disp = (int64_t)target_va - (int64_t)(text_va + r->off + 4u);
            x64put32(file + text_off + r->off, (uint32_t)(int32_t)disp);
            continue;
        }
        if (r->call || r->jmp) {
            if (r->off + 5 > agg->code_len) continue;
            uint64_t target_va;
            if (r->space == 0) target_va = text_va + r->target;
            else if (r->space == 3) {
                if (r->target >= nimports) return 1;
                target_va = stubs_va + (uint64_t)r->target * 6u;
            } else return 1;
            uint8_t *loc = file + text_off + r->off;
            loc[0] = r->jmp ? 0xE9 : 0xE8;
            int64_t disp = (int64_t)target_va - (int64_t)(text_va + r->off + 5u);
            x64put32(loc + 1, (uint32_t)(int32_t)disp);
            continue;
        }
        if (r->off + 7 > agg->code_len) continue;
        uint64_t target_va;
        bool got = false;
        if (r->space == 0) target_va = text_va + r->target;
        else if (r->space == 1) target_va = data_va + r->target;
        else if (r->space == 2) target_va = const_va + r->target;
        else {
            if (r->target >= nimports) return 1;
            target_va = got_va + r->target * 8u;
            got = true;
        }
        uint8_t *loc = file + text_off + r->off;
        loc[1] = got ? 0x8BU : 0x8DU;
        int64_t disp = (int64_t)target_va - (int64_t)(text_va + r->off + 7u);
        x64put32(loc + 3, (uint32_t)(int32_t)disp);
    }
    for (uint32_t i = 0; i < layout.refs.count; i++) {
        const X64TlsRel *tr = &layout.refs.data[i];
        if (tr->off + 7u > agg->code_len) return 1;
        uint8_t *loc = file + text_off + tr->off;
        /* A compiler may add @GOTTPOFF directly to the thread pointer.
         * Relocate only the displacement and preserve the original opcode. */
        uint64_t slot_va = got_va + tr->got_off;
        int64_t disp = (int64_t)slot_va - (int64_t)(text_va + tr->off + 7u);
        x64put32(loc + 3, (uint32_t)(int32_t)disp);
    }
    for (uint32_t i = 0; i < agg->ntlsoff; i++) {
        const X64TlsOff *o = &agg->tlsoff[i];
        if (o->target >= agg->nsym || !agg->sym[o->target].is_tls ||
            o->off + 4u > agg->code_len) {
            fprintf(stderr, "cfabric: invalid x86-64 DTPOFF32 relocation\n");
            return 1;
        }
        const X64Sym *sym = &agg->sym[o->target];
        uint64_t val = sym->is_tbss ? (uint64_t)tbss_base + sym->offset : sym->offset;
        val += (uint64_t)o->addend;
        x64put32(file + text_off + o->off, (uint32_t)val);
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
            uint64_t slot_va = got_va + start_idx * 8u;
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
            uint64_t init_slot = got_va + start_idx * 8u;
            uint32_t disp = (uint32_t)(init_slot - (entry_va + w + 6u));
            e[w++] = 0xFF; e[w++] = 0x15; x64put32(e + w, disp); w += 4;
            e[w++] = 0x44; e[w++] = 0x89; e[w++] = 0xF7; /* mov edi,r14d */
            e[w++] = 0x4C; e[w++] = 0x89; e[w++] = 0xEE; /* mov rsi,r13 */
            e[w++] = 0x4C; e[w++] = 0x89; e[w++] = 0xFA; /* mov rdx,r15 */
            e[w++] = 0x49; e[w++] = 0xB8; x64put64(e + w, main_va); w += 8;
            e[w++] = 0x41; e[w++] = 0xFF; e[w++] = 0xD0; /* call r8 */
            e[w++] = 0x89; e[w++] = 0xC7; /* mov edi,eax */
            int exit_idx = x64_import_find(&imports, "exit");
            uint64_t exit_slot = got_va + exit_idx * 8u;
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
            uint64_t csu_slot = got_va + start_idx * 8u;
            uint32_t disp = (uint32_t)(csu_slot - (entry_va + w + 6u));
            e[w++] = 0xFF; e[w++] = 0x15; x64put32(e + w, disp); w += 4;
            e[w++] = 0x48; e[w++] = 0x8B; e[w++] = 0x10; /* mov rdx,[rax] */
            e[w++] = 0x44; e[w++] = 0x89; e[w++] = 0xEF; /* mov edi,r13d */
            e[w++] = 0x4C; e[w++] = 0x89; e[w++] = 0xF6; /* mov rsi,r14 */
            e[w++] = 0x49; e[w++] = 0xB8; x64put64(e + w, main_va); w += 8;
            e[w++] = 0x41; e[w++] = 0xFF; e[w++] = 0xD0; /* call r8 */
            e[w++] = 0x89; e[w++] = 0xC7; /* mov edi,eax */
            int exit_idx = x64_import_find(&imports, "exit");
            uint64_t exit_slot = got_va + exit_idx * 8u;
            disp = (uint32_t)(exit_slot - (entry_va + w + 6u));
            e[w++] = 0xFF; e[w++] = 0x15; x64put32(e + w, disp); w += 4;
            e[w++] = 0x0F; e[w++] = 0x0B;
        } else if (dragonfly_entry) {
            e[w++] = 0x48; e[w++] = 0x83; e[w++] = 0xE4; e[w++] = 0xF0; /* and rsp,-16 */
            e[w++] = 0x57; /* push rdi (ap) */
            e[w++] = 0x56; /* push rsi (cleanup) */
            int init_tls_idx = x64_import_find(&imports, "_init_tls");
            uint64_t slot = got_va + init_tls_idx * 8u;
            uint32_t disp = (uint32_t)(slot - (entry_va + w + 6u));
            e[w++] = 0xFF; e[w++] = 0x15; x64put32(e + w, disp); w += 4;
            int rtld_idx = x64_import_find(&imports, "_rtld_call_init");
            slot = got_va + rtld_idx * 8u;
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
            int atx_idx = x64_import_find(&imports, "atexit");
            slot = got_va + atx_idx * 8u;
            disp = (uint32_t)(slot - (entry_va + w + 6u));
            e[w++] = 0xFF; e[w++] = 0x15; x64put32(e + w, disp); w += 4;
            e[w++] = 0x44; e[w++] = 0x89; e[w++] = 0xE7; /* mov edi,r12d */
            e[w++] = 0x4C; e[w++] = 0x89; e[w++] = 0xEE; /* mov rsi,r13 */
            e[w++] = 0x4C; e[w++] = 0x89; e[w++] = 0xF2; /* mov rdx,r14 */
            e[w++] = 0x49; e[w++] = 0xB8; x64put64(e + w, main_va); w += 8;
            e[w++] = 0x41; e[w++] = 0xFF; e[w++] = 0xD0; /* call r8 */
            e[w++] = 0x89; e[w++] = 0xC7; /* mov edi,eax */
            int exit_idx = x64_import_find(&imports, "exit");
            slot = got_va + exit_idx * 8u;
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
            uint64_t slot_va = got_va + start_idx * 8u;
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
            uint64_t slot_va = got_va + start_idx * 8u;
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
        if (exports[i].is_tls) {
            s[4] = 0x16; /* STB_GLOBAL | STT_TLS */
            x64put16(s + 6, 1);
            uint64_t val = exports[i].is_tbss ? (uint64_t)tbss_base + exports[i].offset
                                              : exports[i].offset;
            x64put64(s + 8, val);
            x64put64(s + 16, exports[i].size);
        } else {
            s[4] = (uint8_t)(0x10 | (exports[i].is_code ? 2 : 1));
            x64put16(s + 6, 1);
            uint64_t val = exports[i].is_code ? text_va + exports[i].offset
                                              : data_va + exports[i].offset;
            x64put64(s + 8, val);
            x64put64(s + 16, 0);
        }
    }
    for (uint32_t i = 0; i < nvars; i++) {
        uint8_t *s = file + dynsym_off + (1u + nimports + nexports + i) * 24u;
        x64put32(s, var_name_off[i]);
        s[4] = 0x11; /* STB_GLOBAL | STT_OBJECT */
        x64put16(s + 6, 1);
        x64put64(s + 8, exvars_va + i * 8u);
        x64put64(s + 16, 8);
    }
    for (uint32_t i = 0; i < ntls_imports; i++) {
        uint8_t *s = file + dynsym_off + (1u + nimports + nexports + nvars + i) * 24u;
        x64put32(s, tls_name_off[i]);
        s[4] = 0x16; /* STB_GLOBAL | STT_TLS */
        x64put16(s + 6, 0);
        x64put64(s + 8, 0);
        x64put64(s + 16, 0);
    }
    for (uint32_t i = 0; i < ntls_locals; i++) {
        const X64Sym *sym = &agg->sym[local_tls_syms[i]];
        uint8_t *s = file + dynsym_off + (tls_local_base + i) * 24u;
        x64put32(s, local_name_off[i]);
        s[4] = 0x06; /* STB_LOCAL | STT_TLS */
        x64put16(s + 6, 1);
        x64put64(s + 8, sym->is_tbss ? (uint64_t)tbss_base + sym->offset : sym->offset);
        x64put64(s + 16, sym->size);
    }
    uint32_t *buckets = calloc(nbucket, 4), *chains = calloc(nsyms, 4);
    if (!buckets || !chains) cf_die(0, "out of memory");
    for (uint32_t idx = 1; idx <= nglobal_syms; idx++) {
        const char *nm = idx <= nimports ? imports.names[idx - 1]
                         : idx <= nimports + nexports ? exports[idx - 1 - nimports].name
                         : idx <= nimports + nexports + nvars ? var_names[idx - 1 - nimports - nexports]
                         : layout.imports.names[idx - 1 - nimports - nexports - nvars];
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
        x64put64(r, got_va + i * 8u);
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
    for (uint32_t i = 0; i < layout.refs.count; i++) {
        const X64TlsRel *tr = &layout.refs.data[i];
        if (!tr->is_leader) continue;
        if (openbsd_exe) {
            if (!tr->is_import && tr->target < agg->nsym) {
                const X64Sym *sym = &agg->sym[tr->target];
                uint64_t val = sym->is_tbss ? (uint64_t)tbss_base + sym->offset
                                            : sym->offset;
                int64_t tpoff = (int64_t)val - (int64_t)openbsd_tls_offset;
                x64put64(file + data_off_file + got_off + tr->got_off, (uint64_t)tpoff);
            }
            continue;
        }
        ridx += x64_tls_emit_rela(file + rela_off + ridx * 24u, got_va, tr);
    }
    /* Dynamic table. */
    uint8_t *dyn = file + data_off_file + dynamic_rel;
    uint64_t dv[14][2];
    unsigned di = 0;
    dv[di][0] = 1; dv[di++][1] = needed_off;
    if (add_libm) { dv[di][0] = 1; dv[di++][1] = libm_needed_off; }
    if (shared) { dv[di][0] = 14; dv[di++][1] = soname_off; }
    dv[di][0] = 4; dv[di++][1] = hash_va;
    dv[di][0] = 5; dv[di++][1] = dynstr_va;
    dv[di][0] = 6; dv[di++][1] = dynsym_va;
    dv[di][0] = 10; dv[di++][1] = dynstr_len;
    dv[di][0] = 11; dv[di++][1] = 24;
    dv[di][0] = 7; dv[di++][1] = rela_va;
    dv[di][0] = 8; dv[di++][1] = rela_size;
    dv[di][0] = 9; dv[di++][1] = 24;
    if (shared && layout.needs_static) { dv[di][0] = 30; dv[di++][1] = 0x10; }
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
        if (has_tls)
            PHDR(file + 64 + 4 * 56, 7, 4, data_off_file + tls_rel, tls_va,
                 agg->tdata_len, tls_memsz, tls_align);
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
        if (has_tls) {
            uint32_t tls_ph = 6u + (note_size ? 1u : 0u);
            PHDR(file + 64 + tls_ph * 56, 7, 4, data_off_file + tls_rel, tls_va,
                 agg->tdata_len, tls_memsz, tls_align);
        }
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
    free(file); free(dynstr.data); free(imp_name_off); free(exp_name_off);
    free(exports); x64_tls_free_layout(&layout); free(tls_name_off);
    free(local_name_off); free(agg_dynsym); free(local_tls_syms);
    if (!ok) {
        fprintf(stderr, "cfabric: cannot write '%s'\n", path);
        return 1;
    }
    return 0;
}

static bool x64_elf_object_cb(void *ctx, const char *path) {
    return x64_load_elf_object(ctx, path) == 0;
}

int cf_x64_link_elf_files(const char *const *paths, int count, const char *out_path, bool shared) {
    if (count <= 0) cf_die(0, "--link requires at least one input file");
    X64Agg agg;
    memset(&agg, 0, sizeof(agg));
    uint32_t saved = g_cf.cli_flags;
    g_cf.cli_flags &= ~CLI_HOSTED_EXE;
    g_cf.cli_flags |= CLI_HOSTED_OBJ;
    if (shared) g_cf.cli_flags |= CLI_PIC | CLI_SHARED;
    for (int i = 0; i < count; i++) {
        size_t n = strlen(paths[i]);
        if (n >= 2 && (!strcmp(paths[i] + n - 2, ".o") || !strcmp(paths[i] + n - 2, ".a"))) {
            bool is_arc = !strcmp(paths[i] + n - 2, ".a");
            if (is_arc) {
                if (!cf_object_load_archive(&agg, x64_elf_object_cb, paths[i])) {
                    x64_free_agg(&agg); g_cf.cli_flags = saved; return 1;
                }
            } else if (x64_load_elf_object(&agg, paths[i])) {
                x64_free_agg(&agg); g_cf.cli_flags = saved; return 1;
            }
            continue;
        }
        CfLanguage language = cf_link_source_language(paths[i]);
        const char *src = cf_load_source(paths[i]);
        if (!src) { fprintf(stderr, "%s\n", g_cf.last_err); x64_free_agg(&agg); g_cf.cli_flags = saved; return 1; }
        cf_frontend_compile(language, src, paths[i]);
        if (x64_snapshot_unit(&agg)) { x64_free_agg(&agg); g_cf.cli_flags = saved; return 1; }
    }
    g_cf.cli_flags = saved;
    int rc = x64_elf_image(&agg, out_path, shared, out_path);
    x64_free_agg(&agg);
    if (rc == 0 && !shared && chmod(out_path, 0755) != 0) {
        perror(out_path);
        return 1;
    }
    return rc;
}

/* --- x86-64 ELF relocatable object -------------------------------------- */
/* Keep the frontend IDs until the relocations have been written. Reducing
 * references to offsets loses the identity of interposable and TLS symbols. */
enum {
    X_NULL, X_TEXT, X_RODATA, X_DATA, X_BSS, X_RELA_TEXT, X_RELA_DATA,
    X_SYMTAB, X_STRTAB, X_STACK, X_TDATA, X_TBSS, X_RELA_TDATA, X_RELA_TBSS,
    X_COUNT
};

/* A named ELF section from __attribute__((section("..."))). The default
 * .text/.data stay on the single-blob fast path; anything sectioned gets
 * its own alloc section (copied core ranges for text, its own data build)
 * plus a .rela<name> section. */
typedef struct {
    const char *name;        /* into the frontend string pool */
    char *rela_name;         /* malloc'd ".rela" + name */
    unsigned idx, rela_idx;  /* ELF section indices */
    bool exec, writable, is_bss;
    X64DataBuild build;      /* data sections */
    uint8_t *text;           /* text sections: copied core bytes */
    uint32_t text_size, text_cap, align, cursor, nreloc, reloc_cursor;
    uint32_t nreloc_base;    /* object-ref reloc count before asmsec additions */
} X64CustomSec;

typedef struct {
    Elf64_Sym *symbols;
    uint32_t nsym, sym_cap, first_global, *cores, *globals, *externs;
    uint8_t *strings;
    uint32_t length, capacity;
    X64DataBuild data, tls, tbss, *current;
    uint32_t data_align, tls_align, tbss_align;
    X64CustomSec *custom;
    uint32_t ncustom, custom_cap;
    uint32_t *core_secidx, *core_secoff, *core_custom;   /* per core */
    uint32_t *glob_secidx, *glob_secoff, *glob_custom;   /* per global */
    uint32_t *core_order, core_order_count;              /* cores sorted by jit_offset */
    uint32_t *glob_order, glob_order_count;              /* globals sorted by data_off */
    uint32_t text_relocs_default;
    uint32_t *sym_ht;                                    /* name -> first symbol id (1-based) */
    uint32_t sym_ht_cap;
} X64ElfObject;

static uint32_t x64elf_hash_name(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; }
    return h;
}

static void x64elf_sym_ht_rehash(X64ElfObject *obj, uint32_t ncap) {
    uint32_t *nt = calloc(ncap, sizeof(*nt));
    if (!nt) cf_die(0, "cannot allocate x86-64 symbol hash table");
    uint32_t mask = ncap - 1;
    for (uint32_t i = 1; i < obj->nsym; i++) {
        if (!obj->symbols[i].st_name) continue;
        const char *nm = (const char *)obj->strings + obj->symbols[i].st_name;
        uint32_t sl = x64elf_hash_name(nm) & mask;
        while (nt[sl]) {
            if (!strcmp((const char *)obj->strings + obj->symbols[nt[sl]].st_name, nm))
                break;
            sl = (sl + 1) & mask;
        }
        if (!nt[sl]) nt[sl] = i;
    }
    free(obj->sym_ht);
    obj->sym_ht = nt;
    obj->sym_ht_cap = ncap;
}

static void x64elf_sym_ht_insert(X64ElfObject *obj, uint32_t id, const char *name) {
    if (!name || !*name) return;
    if (!obj->sym_ht_cap || obj->nsym * 10 >= obj->sym_ht_cap * 7)
        x64elf_sym_ht_rehash(obj, obj->sym_ht_cap ? obj->sym_ht_cap * 2 : 512);
    uint32_t mask = obj->sym_ht_cap - 1;
    uint32_t sl = x64elf_hash_name(name) & mask;
    while (obj->sym_ht[sl]) {
        if (!strcmp((const char *)obj->strings + obj->symbols[obj->sym_ht[sl]].st_name, name))
            return;
        sl = (sl + 1) & mask;
    }
    obj->sym_ht[sl] = id;
}

static uint32_t x64elf_sym_ht_find(const X64ElfObject *obj, const char *name) {
    if (!obj->sym_ht_cap || !name || !*name) return 0;
    uint32_t mask = obj->sym_ht_cap - 1;
    for (uint32_t sl = x64elf_hash_name(name) & mask;; sl = (sl + 1) & mask) {
        uint32_t id = obj->sym_ht[sl];
        if (!id) return 0;
        if (!strcmp((const char *)obj->strings + obj->symbols[id].st_name, name))
            return id;
    }
}

static X64CustomSec *x64elf_custom(X64ElfObject *obj, const char *name, bool exec) {
    for (uint32_t i = 0; i < obj->ncustom; i++)
        if (obj->custom[i].exec == exec && !strcmp(obj->custom[i].name, name))
            return &obj->custom[i];
    obj->custom = x64grow(obj->custom, &obj->custom_cap, obj->ncustom + 1, sizeof(*obj->custom));
    X64CustomSec *cs = &obj->custom[obj->ncustom++];
    memset(cs, 0, sizeof(*cs));
    cs->name = name;
    cs->exec = exec;
    cs->is_bss = !exec;
    cs->idx = X_COUNT + obj->ncustom - 1;
    size_t len = strlen("rela") + strlen(name) + 2;
    cs->rela_name = malloc(len);
    if (!cs->rela_name) cf_die(0, "out of memory");
    snprintf(cs->rela_name, len, ".rela%s", name);
    return cs;
}

/* The defined core whose emitted range [jit_offset, next core) holds a
 * jit_buf offset, or UINT32_MAX. core_order is sorted by jit_offset. */
static uint32_t x64elf_core_at_offset(const X64ElfObject *obj, uint32_t off) {
    uint32_t lo = 0, hi = obj->core_order_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (g_cf.cores[obj->core_order[mid]].jit_offset <= off) lo = mid + 1;
        else hi = mid;
    }
    return lo ? obj->core_order[lo - 1] : UINT32_MAX;
}

/* The global whose storage [data_off, data_off+byte_size) holds a data_off
 * target (or the last global at or before it, for end-of-object pointers). */
static uint32_t x64elf_global_at_offset(const X64ElfObject *obj, uint32_t off) {
    uint32_t lo = 0, hi = obj->glob_order_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (g_cf.globals[obj->glob_order[mid]].data_off <= off) lo = mid + 1;
        else hi = mid;
    }
    if (!lo) return UINT32_MAX;
    uint32_t id = obj->glob_order[lo - 1];
    const GlobalVar *v = &g_cf.globals[id];
    if (off < v->data_off + v->byte_size || lo == obj->glob_order_count) return id;
    return id;
}

static uint32_t x64elf_symbol(X64ElfObject *obj, const char *name, unsigned section,
                              unsigned binding, unsigned type, unsigned visibility,
                              uint32_t value, uint32_t size) {
    if (obj->nsym >= obj->sym_cap) {
        uint32_t cap = obj->sym_cap ? obj->sym_cap * 2 : 256;
        Elf64_Sym *syms = realloc(obj->symbols, cap * sizeof(*syms));
        if (!syms) cf_die(0, "cannot grow x86-64 symbol table");
        obj->symbols = syms;
        obj->sym_cap = cap;
    }
    uint32_t id = obj->nsym++;
    Elf64_Sym *s = &obj->symbols[id];
    if (name)
        s->st_name = x64append(&obj->strings, &obj->length, &obj->capacity,
                               name, (uint32_t)strlen(name) + 1);
    s->st_info = ELF64_ST_INFO(binding, type);
    s->st_shndx = section;
    s->st_other = visibility == VIS_HIDDEN ? STV_HIDDEN :
                  visibility == VIS_PROTECTED ? STV_PROTECTED :
                  visibility == VIS_INTERNAL ? STV_INTERNAL : STV_DEFAULT;
    s->st_value = value;
    s->st_size = size;
    if (name && *name) x64elf_sym_ht_insert(obj, id, name);
    return id;
}

static uint32_t x64elf_extern(X64ElfObject *obj, uint32_t id) {
    if (id >= g_cf.extern_count) cf_die(0, "invalid x86-64 external reference");
    if (obj->externs[id]) return obj->externs[id];
    const ExternFn *ef = &g_cf.externs[id];
    const char *name = x64_extern_name(ef);
    /* Scan locals too: a TU-local definition (e.g. an inline-asm label)
     * satisfies the extern reference within this object. */
    uint32_t found = x64elf_sym_ht_find(obj, name);
    if (found) return obj->externs[id] = found;
    return obj->externs[id] = x64elf_symbol(obj, name, SHN_UNDEF,
        ef->weak_undefined ? STB_WEAK : STB_GLOBAL, ef->thread_local ? STT_TLS : STT_NOTYPE,
        ef->visibility, 0, 0);
}

static void x64elf_begin(void *ctx, const GlobalVar *var, bool initialized) {
    X64ElfObject *obj = ctx;
    unsigned align = var->alignment ? var->alignment : cf_type_align(var->type);
    if (var->thread_local) {
        uint32_t id = (uint32_t)(var - g_cf.globals);
        if (initialized) {
            obj->current = &obj->tls;
            if (align > obj->tls_align) obj->tls_align = align;
            obj->tls.cursor = x64align(obj->tls.size, align);
            obj->tls.size = obj->tls.cursor;
            obj->symbols[obj->globals[id]].st_shndx = X_TDATA;
            obj->symbols[obj->globals[id]].st_value = obj->tls.cursor;
        } else {
            obj->current = &obj->tbss;
            if (align > obj->tbss_align) obj->tbss_align = align;
            obj->tbss.cursor = x64align(obj->tbss.size, align);
            obj->tbss.size = obj->tbss.cursor;
            obj->symbols[obj->globals[id]].st_shndx = X_TBSS;
            obj->symbols[obj->globals[id]].st_value = obj->tbss.cursor;
        }
    } else if (obj->glob_custom && obj->glob_custom[var - g_cf.globals]) {
        uint32_t id = (uint32_t)(var - g_cf.globals);
        X64CustomSec *cs = &obj->custom[obj->glob_custom[id] - 1];
        obj->current = &cs->build;
        obj->current->skip = false;
        obj->current->cursor = obj->glob_secoff[id];
        x64_need(obj->current, obj->current->cursor);
    } else {
        obj->current = &obj->data;
        if (align > obj->data_align) obj->data_align = align;
        x64d_begin(obj->current, var, initialized);
    }
}

static void x64elf_zeros(void *ctx, uint32_t count) {
    x64d_zeros(((X64ElfObject *)ctx)->current, count);
}
static void x64elf_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    x64d_bytes(((X64ElfObject *)ctx)->current, bytes, count);
}
static void x64elf_pointer(void *ctx, const GlobalInit *init) {
    x64d_pointer(((X64ElfObject *)ctx)->current, init);
}

static void x64elf_data_relocs(X64ElfObject *obj, const X64DataBuild *d, Elf64_Rela *rel) {
    for (uint32_t i = 0; i < d->nptr; i++) {
        const X64Ptr *p = &d->ptrs[i];
        uint32_t sym = 0;
        int64_t addend = p->addend;
        switch (p->init_kind) {
        case INIT_CORE:
            sym = obj->cores[p->target];
            if (!sym && !g_cf.cores[p->target].is_defined) {
                const char *nm = g_cf.cores[p->target].name;
                for (uint32_t i = 0; i < g_cf.extern_count && !sym; i++)
                    if (!strcmp(x64_extern_name(&g_cf.externs[i]), nm))
                        sym = x64elf_extern(obj, i);
                if (!sym)
                    sym = x64elf_symbol(obj, nm, SHN_UNDEF, STB_GLOBAL,
                                        STT_FUNC, VIS_DEFAULT, 0, 0);
            }
            break;
        case INIT_GLOBAL: sym = obj->globals[cf_global_definition(p->target)]; break;
        case INIT_EXTERN: sym = x64elf_extern(obj, p->target); break;
        case INIT_STRING: sym = X_RODATA; break;
        case INIT_LABEL: {
            uint32_t loff = cf_x64_label_offset(p->target);
            uint32_t core = x64elf_core_at_offset(obj, loff);
            if (core == UINT32_MAX) cf_die(0, "computed-goto label outside any function");
            if (obj->core_custom[core]) {
                sym = obj->core_secidx[core];
                addend += (int64_t)(obj->core_secoff[core] +
                                    (loff - g_cf.cores[core].jit_offset));
            } else {
                sym = X_TEXT;
                addend += loff;
            }
            break;
        }
        }
        if (!sym) cf_die(0, "missing x86-64 initializer symbol");
        /* RELA carries the addend, including offsets of computed-goto labels. */
        unsigned type = p->pc_rel ? (p->width == 4 ? R_X86_64_PC32 : R_X86_64_PC64)
                                  : p->width == 4 ? R_X86_64_32 : R_X86_64_64;
        rel[i] = (Elf64_Rela){p->off, ELF64_R_INFO(sym, type), addend};
    }
}

/* Count text relocations per destination section (default .text plus one
 * per named text section) so their .rela sections can be sized. */
static uint32_t x64elf_count_text_relocs(X64ElfObject *obj) {
    uint32_t def = 0;
    for (size_t i = 0; i < cf_object_ref_count(); i++) {
        enum CfObjectTarget kind;
        uint32_t off, target;
        cf_object_ref_get(i, &off, &kind, &target, NULL);
        if ((uint64_t)off + 7 > g_cf.jit_len) cf_die(0, "invalid x86-64 text relocation");
        uint32_t core = x64elf_core_at_offset(obj, off);
        if (core == UINT32_MAX) cf_die(0, "x86-64 text relocation outside any function");
        if (obj->core_custom[core]) obj->custom[obj->core_custom[core] - 1].nreloc++;
        else def++;
    }
    return def;
}

static void x64elf_text_relocs(X64ElfObject *obj, uint8_t *file, CfElfSectionInfo *sec) {
    uint32_t def_cursor = 0;
    for (uint32_t i = 0; i < obj->ncustom; i++) obj->custom[i].reloc_cursor = 0;
    for (size_t i = 0; i < cf_object_ref_count(); i++) {
        enum CfObjectTarget kind;
        uint32_t off, target, sym = 0, type = R_X86_64_PC32;
        int64_t addend = -4, ref_addend = 0;
        cf_object_ref_get_ex(i, &off, &kind, &target, NULL, &ref_addend);
        if ((uint64_t)off + 7 > g_cf.jit_len) cf_die(0, "invalid x86-64 text relocation");
        uint32_t src_core = x64elf_core_at_offset(obj, off);
        if (src_core == UINT32_MAX) cf_die(0, "x86-64 text relocation outside any function");
        X64CustomSec *dest = obj->core_custom[src_core]
            ? &obj->custom[obj->core_custom[src_core] - 1] : NULL;
        uint32_t map_off = dest ? obj->core_secoff[src_core] + (off - g_cf.cores[src_core].jit_offset)
                                : off;
        switch (kind) {
        case CF_OBJ_CORE:
            if (!g_cf.cores[target].is_defined) {
                /* Declared-but-not-defined placeholder core (e.g. an
                 * extern function's address taken): resolve by name as
                 * an extern instead of a bogus .text-relative addend. */
                const char *nm = g_cf.cores[target].name;
                for (uint32_t i = 0; i < g_cf.extern_count && !sym; i++)
                    if (!strcmp(x64_extern_name(&g_cf.externs[i]), nm))
                        sym = x64elf_extern(obj, i);
                if (!sym)
                    sym = x64elf_symbol(obj, nm, SHN_UNDEF, STB_GLOBAL,
                                        STT_FUNC, VIS_DEFAULT, 0, 0);
                type = R_X86_64_GOTPCREL;
            } else if (cf_preemptible_function(&g_cf.cores[target])) {
                sym = obj->cores[target];
                type = R_X86_64_GOTPCREL;
            } else if (obj->core_custom[target]) {
                sym = obj->core_secidx[target];
                addend += obj->core_secoff[target];
            } else {
                sym = X_TEXT;
                addend += g_cf.cores[target].jit_offset;
            }
            break;
        case CF_OBJ_GLOBAL: {
            uint32_t gid = x64elf_global_at_offset(obj, target);
            if (gid == UINT32_MAX) cf_die(0, "x86-64 global relocation outside any object");
            if (obj->glob_custom[gid]) {
                sym = obj->glob_secidx[gid];
                addend += obj->glob_secoff[gid] + (target - g_cf.globals[gid].data_off);
            } else {
                sym = X_DATA;
                addend += target;
            }
            break;
        }
        case CF_OBJ_STRING: sym = X_RODATA; addend += target; break;
        case CF_OBJ_EXTERN:
            sym = x64elf_extern(obj, target);
            type = R_X86_64_GOTPCREL;
            break;
        case CF_OBJ_TLS_GLOBAL:
            sym = obj->globals[cf_global_definition(target)];
            type = R_X86_64_GOTTPOFF;
            break;
        case CF_OBJ_TLS_EXTERN:
            sym = x64elf_extern(obj, target);
            type = R_X86_64_GOTTPOFF;
            break;
        case CF_OBJ_TLSGD_GLOBAL:
            sym = obj->globals[cf_global_definition(target)];
            type = R_X86_64_TLSGD;
            break;
        case CF_OBJ_TLSGD_EXTERN:
            sym = x64elf_extern(obj, target);
            type = R_X86_64_TLSGD;
            break;
        case CF_OBJ_TLSDESC_GLOBAL:
            sym = obj->globals[cf_global_definition(target)];
            type = R_X86_64_GOTPC32_TLSDESC;
            break;
        case CF_OBJ_TLSDESC_EXTERN:
            sym = x64elf_extern(obj, target);
            type = R_X86_64_GOTPC32_TLSDESC;
            break;
        case CF_OBJ_CORE_ABS64:
            addend = ref_addend;
            if (!g_cf.cores[target].is_defined) {
                const char *nm = g_cf.cores[target].name;
                for (uint32_t i2 = 0; i2 < g_cf.extern_count && !sym; i2++)
                    if (!strcmp(x64_extern_name(&g_cf.externs[i2]), nm))
                        sym = x64elf_extern(obj, i2);
                if (!sym)
                    sym = x64elf_symbol(obj, nm, SHN_UNDEF, STB_GLOBAL,
                                        STT_FUNC, VIS_DEFAULT, 0, 0);
            } else if (obj->core_custom[target]) {
                sym = obj->cores[target];
                if (!sym) { sym = obj->core_secidx[target]; addend = ref_addend + (int64_t)obj->core_secoff[target]; }
                else addend = ref_addend;
            } else {
                sym = obj->cores[target];
                addend = ref_addend;
            }
            if (sym) type = R_X86_64_64;
            break;
        case CF_OBJ_EXTERN_ABS64:
            sym = x64elf_extern(obj, target);
            addend = ref_addend;
            type = R_X86_64_64;
            break;
        case CF_OBJ_PLT_EXTERN:
            sym = x64elf_extern(obj, target);
            type = R_X86_64_PLT32;
            break;
        case CF_OBJ_PC32_EXTERN:
            sym = x64elf_extern(obj, target);
            type = R_X86_64_PC32;
            break;
        case CF_OBJ_ABS32_EXTERN:
            sym = x64elf_extern(obj, target);
            addend = ref_addend;
            type = R_X86_64_32S;
            break;
        case CF_OBJ_GLOBAL_ABS64: {
            uint32_t gid = x64elf_global_at_offset(obj, target);
            if (gid == UINT32_MAX) cf_die(0, "x86-64 global relocation outside any object");
            uint32_t def = cf_global_definition(gid);
            if (obj->glob_custom[gid]) {
                sym = obj->glob_secidx[gid];
                addend = ref_addend + (int64_t)obj->glob_secoff[gid] +
                         (int64_t)(target - g_cf.globals[gid].data_off);
            } else {
                sym = obj->globals[def];
                addend = ref_addend + (int64_t)(target - g_cf.globals[gid].data_off);
            }
            type = R_X86_64_64;
            break;
        }
        }
        if (!sym) cf_die(0, "missing x86-64 symbol at text offset %u", off);
        uint8_t *text = file + sec[dest ? dest->idx : X_TEXT].offset;
        Elf64_Rela *rel = (Elf64_Rela *)(file + sec[dest ? dest->rela_idx : X_RELA_TEXT].offset) +
                          (dest ? dest->reloc_cursor++ : def_cursor++);
        /* A GOT slot holds the address. Load it with MOV instead of LEA. */
        if (type == R_X86_64_GOTPCREL || type == R_X86_64_GOTTPOFF)
            text[map_off + 1] = 0x8b;
        *rel = (Elf64_Rela){(type == R_X86_64_64 && (kind == CF_OBJ_CORE_ABS64 || kind == CF_OBJ_GLOBAL_ABS64 || kind == CF_OBJ_EXTERN_ABS64)) ||
                            kind == CF_OBJ_PLT_EXTERN || kind == CF_OBJ_PC32_EXTERN ||
                            kind == CF_OBJ_ABS32_EXTERN
                                ? map_off : map_off + 3,
                            ELF64_R_INFO(sym, type), addend};
    }
}

static int x64elf_cmp_core_id(const void *a, const void *b) {
    uint32_t ia = *(const uint32_t *)a, ib = *(const uint32_t *)b;
    uint32_t oa = g_cf.cores[ia].jit_offset, ob = g_cf.cores[ib].jit_offset;
    return (oa > ob) - (oa < ob);
}

static int x64elf_cmp_glob_id(const void *a, const void *b) {
    uint32_t ia = *(const uint32_t *)a, ib = *(const uint32_t *)b;
    uint32_t oa = g_cf.globals[ia].data_off, ob = g_cf.globals[ib].data_off;
    return (oa > ob) - (oa < ob);
}

int cf_x64_write_elf_object(const char *path) {
    X64ElfObject obj = {.nsym = 1, .data_align = 8, .tls_align = 1, .tbss_align = 1};
    CfElfSectionInfo *sec = NULL;
    obj.core_secidx = calloc(g_cf.core_count ? g_cf.core_count : 1, sizeof(uint32_t));
    obj.core_secoff = calloc(g_cf.core_count ? g_cf.core_count : 1, sizeof(uint32_t));
    obj.core_custom = calloc(g_cf.core_count ? g_cf.core_count : 1, sizeof(uint32_t));
    obj.glob_secidx = calloc(g_cf.global_count ? g_cf.global_count : 1, sizeof(uint32_t));
    obj.glob_secoff = calloc(g_cf.global_count ? g_cf.global_count : 1, sizeof(uint32_t));
    obj.glob_custom = calloc(g_cf.global_count ? g_cf.global_count : 1, sizeof(uint32_t));
    obj.core_order = malloc((g_cf.core_count ? g_cf.core_count : 1) * sizeof(uint32_t));
    obj.glob_order = malloc((g_cf.global_count ? g_cf.global_count : 1) * sizeof(uint32_t));
    if (!obj.core_secidx || !obj.core_secoff || !obj.core_custom || !obj.glob_secidx ||
        !obj.glob_secoff || !obj.glob_custom || !obj.core_order || !obj.glob_order)
        cf_die(0, "cannot allocate x86-64 ELF section maps");
    /* Discovery: group sectioned cores/globals into named sections before
     * any symbol exists, so section indices are known up front. Cores keep
     * their jit_buf range inside a copied section buffer; the default
     * .text keeps the whole jit_buf (sectioned copies are duplicates the
     * linker discards with their section, never reached by fallthrough
     * from .text because calls go through relocations). */
    for (uint32_t i = 0; i < g_cf.core_count; i++)
        if (g_cf.cores[i].is_defined && g_cf.cores[i].jit_offset != UINT32_MAX)
            obj.core_order[obj.core_order_count++] = i;
    qsort(obj.core_order, obj.core_order_count, sizeof(uint32_t), x64elf_cmp_core_id);
    for (uint32_t k = 0; k < obj.core_order_count; k++) {
        uint32_t i = obj.core_order[k];
        const IPCore *core = &g_cf.cores[i];
        if (!core->section) continue;
        X64CustomSec *cs = x64elf_custom(&obj, g_cf.str_pool + core->section - 1, true);
        uint32_t start = core->jit_offset;
        uint32_t end = k + 1 < obj.core_order_count
            ? g_cf.cores[obj.core_order[k + 1]].jit_offset : g_cf.jit_len;
        cs->cursor = x64align(cs->cursor, 16);
        obj.core_custom[i] = (uint32_t)(cs - obj.custom) + 1;
        obj.core_secidx[i] = cs->idx;
        obj.core_secoff[i] = cs->cursor;
        cs->text = x64grow(cs->text, &cs->text_cap, cs->cursor + (end - start), 1);
        if (cs->cursor > cs->text_size)
            memset(cs->text + cs->text_size, 0, cs->cursor - cs->text_size);
        memcpy(cs->text + cs->cursor, g_cf.jit_buf + start, end - start);
        cs->cursor += end - start;
        cs->text_size = cs->cursor;
    }
    for (uint32_t i = 0; i < g_cf.global_count; i++)
        if (!g_cf.globals[i].replacement)
            obj.glob_order[obj.glob_order_count++] = i;
    qsort(obj.glob_order, obj.glob_order_count, sizeof(uint32_t), x64elf_cmp_glob_id);
    for (uint32_t k = 0; k < obj.glob_order_count; k++) {
        uint32_t i = obj.glob_order[k];
        const GlobalVar *v = &g_cf.globals[i];
        if (!v->section) continue;
        if (v->thread_local)
            cf_die(0, "section attributes on thread-local '%s' are not supported yet", v->name);
        X64CustomSec *cs = x64elf_custom(&obj, g_cf.str_pool + v->section - 1, false);
        uint32_t al = v->alignment ? v->alignment : cf_type_align(v->type);
        if (!al) al = 1;
        cs->cursor = x64align(cs->cursor, al);
        if (al > cs->align) cs->align = al;
        obj.glob_custom[i] = (uint32_t)(cs - obj.custom) + 1;
        obj.glob_secidx[i] = cs->idx;
        obj.glob_secoff[i] = cs->cursor;
        cs->cursor += v->byte_size;
        if (!(v->type.const_quals & 1)) cs->writable = true;
        if (v->has_init) cs->is_bss = false;
    }
    /* Inline-asm side streams (.pushsection blocks): discover their
     * sections alongside attribute sections so indices exist before
     * symbols are assigned. Content is appended after write_globals. */
    uint32_t *chunk_cs = NULL, *chunk_base = NULL;
    uint32_t text_relocs_base = 0;
    if (g_cf.asmsec_chunk_count) {
        chunk_cs = malloc(g_cf.asmsec_chunk_count * sizeof(uint32_t));
        chunk_base = calloc(g_cf.asmsec_chunk_count, sizeof(uint32_t));
        if (!chunk_cs || !chunk_base) cf_die(0, "cannot allocate x86-64 asm section maps");
        for (uint32_t i = 0; i < g_cf.asmsec_chunk_count; i++) chunk_cs[i] = 0xFFFFFFFFu;
        for (uint32_t ei = 0; ei < g_cf.asmsec_emitted_count; ei++) {
            const CfAsmSecChunk *ch = &g_cf.asmsec_chunks[g_cf.asmsec_emitted[ei].chunk];
            if (!ch->name_off) continue;
            const char *nm = g_cf.str_pool + ch->name_off - 1;
            X64CustomSec *cs = NULL;
            for (uint32_t i = 0; i < obj.ncustom; i++)
                if (!strcmp(obj.custom[i].name, nm)) { cs = &obj.custom[i]; break; }
            if (!cs) {
                cs = x64elf_custom(&obj, nm, (ch->flags & 4) != 0);
                cs->is_bss = false;
            }
            if (ch->flags & 1) cs->writable = true;
            if (ch->flags & 4) cs->exec = true;
            chunk_cs[g_cf.asmsec_emitted[ei].chunk] = (uint32_t)(cs - obj.custom) + 1;
        }
    }
    for (uint32_t i = 0; i < obj.ncustom; i++)
        obj.custom[i].rela_idx = X_COUNT + obj.ncustom + i;
    obj.text_relocs_default = x64elf_count_text_relocs(&obj);
    text_relocs_base = obj.text_relocs_default;
    for (uint32_t i = 0; i < obj.ncustom; i++)
        obj.custom[i].nreloc_base = obj.custom[i].nreloc;
    /* Count asmsec relocations into their destination sections. */
    for (uint32_t ei = 0; ei < g_cf.asmsec_emitted_count; ei++) {
        const CfAsmSecEmitted *em = &g_cf.asmsec_emitted[ei];
        const CfAsmSecChunk *ch = &g_cf.asmsec_chunks[em->chunk];
        if (!ch->nreloc) continue;
        if (ch->name_off) {
            obj.custom[chunk_cs[em->chunk] - 1].nreloc += ch->nreloc;
        } else if (em->core >= 0 && obj.core_custom[em->core]) {
            obj.custom[obj.core_custom[em->core] - 1].nreloc += ch->nreloc;
        } else {
            obj.text_relocs_default += ch->nreloc;
        }
    }

    uint32_t ids = g_cf.core_count + g_cf.global_count + g_cf.extern_count;
    obj.sym_cap = ids + X_COUNT + obj.ncustom + DW_SECTIONS + 8;
    obj.symbols = calloc(obj.sym_cap, sizeof(*obj.symbols));
    obj.cores = calloc(ids + 1, sizeof(*obj.cores));
    if (!obj.symbols || !obj.cores) cf_die(0, "cannot allocate x86-64 ELF symbols");
    obj.globals = obj.cores + g_cf.core_count;
    obj.externs = obj.globals + g_cf.global_count;
    x64append(&obj.strings, &obj.length, &obj.capacity, "", 1);

    /* The null symbol stays zero. Section symbols have the same indices as
     * their sections. Assign final symbol indices before creating any RELA. */
    for (unsigned i = X_TEXT; i <= X_BSS; i++)
        x64elf_symbol(&obj, NULL, i, STB_LOCAL, STT_SECTION, VIS_DEFAULT, 0, 0);
    if (obj.ncustom) {
        /* Fill the rela-section indices so each custom section's symbol
         * lands at the index its section header will have. */
        for (unsigned i = X_BSS + 1; i < X_COUNT; i++)
            x64elf_symbol(&obj, NULL, i, STB_LOCAL, STT_SECTION, VIS_DEFAULT, 0, 0);
        for (uint32_t i = 0; i < obj.ncustom; i++)
            x64elf_symbol(&obj, NULL, obj.custom[i].idx, STB_LOCAL, STT_SECTION, VIS_DEFAULT, 0, 0);
    }
    uint32_t debug_sym = obj.nsym;
    CfDwarf dw = {0};
    if (CF_DEBUG) {
        cf_dwarf_build(&dw, 0);
        for (unsigned i = 0; i < DW_SECTIONS; i++)
            x64elf_symbol(&obj, NULL, 0, STB_LOCAL, STT_SECTION, VIS_DEFAULT, 0, 0);
    }
    for (unsigned pass = 0; pass < 2; pass++) {
        bool local = pass == 0;
        if (!local) obj.first_global = obj.nsym;
        for (uint32_t i = 0; i < g_cf.core_count; i++) {
            const IPCore *core = &g_cf.cores[i];
            /* Earlier batches can release the IR after emitting their code. */
            if (!core->is_defined || core->jit_offset == UINT32_MAX ||
                (core->is_static || core->extern_inline) != local)
                continue;
            obj.cores[i] = x64elf_symbol(&obj, core->name,
                obj.core_custom[i] ? obj.core_secidx[i] : X_TEXT,
                (core->is_static || core->extern_inline) ? STB_LOCAL : core->weak ? STB_WEAK : STB_GLOBAL,
                STT_FUNC, core->visibility,
                obj.core_custom[i] ? obj.core_secoff[i] : core->jit_offset, 0);
        }
        for (uint32_t i = 0; i < g_cf.global_count; i++) {
            const GlobalVar *v = &g_cf.globals[i];
            if (v->replacement || v->is_static != local) continue;
            obj.globals[i] = x64elf_symbol(&obj, v->name,
                obj.glob_custom[i] ? obj.glob_secidx[i] : v->thread_local ? X_TDATA : X_DATA,
                v->is_static ? STB_LOCAL : v->weak ? STB_WEAK : STB_GLOBAL,
                v->thread_local ? STT_TLS : STT_OBJECT, v->visibility,
                obj.glob_custom[i] ? obj.glob_secoff[i] : v->data_off, v->byte_size);
        }
        if (local) {
            /* Inline-asm template label definitions become TU-local symbols
             * (values patched after chunk placement below). */
            for (uint32_t li = 0; li < g_cf.asm_label_sym_count; li++) {
                CfAsmLabelSym *ls = &g_cf.asm_label_syms[li];
                /* Skip label symbols whose chunk was never emitted (a
                 * speculative parse recorded the label but its chunk was
                 * rolled back): its value would be chunk_base(0)+off in
                 * .text, and by-name reloc resolution would bind references
                 * to this duplicate instead of the real definition
                 * (int3_selftest_ip in alternative.o). */
                bool emitted = false;
                for (uint32_t ei = 0; ei < g_cf.asmsec_emitted_count; ei++)
                    if (g_cf.asmsec_emitted[ei].chunk == ls->chunk) { emitted = true; break; }
                if (!emitted) continue;
                const CfAsmSecChunk *ch = &g_cf.asmsec_chunks[ls->chunk];
                uint32_t secidx;
                if (ch->name_off) {
                    secidx = obj.custom[chunk_cs[ls->chunk] - 1].idx;
                } else {
                    int32_t cid2 = -1;
                    for (uint32_t ei = 0; ei < g_cf.asmsec_emitted_count; ei++)
                        if (g_cf.asmsec_emitted[ei].chunk == ls->chunk) {
                            cid2 = g_cf.asmsec_emitted[ei].core;
                            break;
                        }
                    secidx = (cid2 >= 0 && obj.core_custom[cid2]) ? obj.core_secidx[cid2] : X_TEXT;
                }
                ls->sym_id = x64elf_symbol(&obj, g_cf.str_pool + ls->name_off, secidx,
                                           STB_LOCAL,
                                           (ch->flags & SHF_EXECINSTR) ? STT_FUNC : STT_NOTYPE,
                                           VIS_DEFAULT, 0, 0);
            }
        }
    }
    /* File-scope asm `.set alias, target` definitions: emit each alias as a
     * defined symbol copying its target's section/value/size. */
    for (uint32_t ai = 0; ai < g_cf.fs_alias_count; ai++) {
        const CfFsAlias *al = &g_cf.fs_aliases[ai];
        const char *anm = g_cf.str_pool + al->name_off;
        const char *tnm = g_cf.str_pool + al->target_off;
        uint32_t target = 0;
        /* Targets may be TU-local (static) symbols, which precede
         * first_global: scan the whole table, not just the globals. */
        for (uint32_t i = 1; i < obj.nsym && !target; i++)
            if (!strcmp((const char *)obj.strings + obj.symbols[i].st_name, tnm))
                target = i;
        if (!target)
            for (uint32_t i = 0; i < g_cf.extern_count && !target; i++)
                if (!strcmp(x64_extern_name(&g_cf.externs[i]), tnm))
                    target = x64elf_extern(&obj, i);
        if (!target)
            cf_die(0, "file-scope asm alias '%s' target '%s' is not defined in this unit", anm, tnm);
        bool exists = false;
        for (uint32_t i = obj.first_global; i < obj.nsym && !exists; i++)
            if (!strcmp((const char *)obj.strings + obj.symbols[i].st_name, anm))
                exists = true;
        if (exists) continue;
        uint32_t id = x64elf_symbol(&obj, anm, obj.symbols[target].st_shndx,
                                    al->weak ? STB_WEAK : STB_GLOBAL,
                                    obj.symbols[target].st_info & 0xf,
                                    VIS_DEFAULT, obj.symbols[target].st_value,
                                    obj.symbols[target].st_size);
        obj.symbols[id].st_other = obj.symbols[target].st_other;
    }
    const CfObjectGlobals writer = {x64elf_begin, x64elf_zeros, x64elf_bytes, x64elf_pointer, NULL, NULL};
    x64_need(&obj.data, g_cf.data_used);
    bool ok = cf_object_write_globals(&obj, &writer);
    if (!ok) goto done;
    /* Append inline-asm side-stream chunk contents after the globals
     * that share their sections; record each chunk's base offset. */
    for (uint32_t ei = 0; ei < g_cf.asmsec_emitted_count; ei++) {
        const CfAsmSecEmitted *em = &g_cf.asmsec_emitted[ei];
        const CfAsmSecChunk *ch = &g_cf.asmsec_chunks[em->chunk];
        if (!ch->name_off) {
            /* Custom-section cores: base is the in-section offset.  Plain
             * .text cores: the JIT offset already is the .text offset --
             * using the core-relative delta here drops core_jit_offset
             * from every LABEL reloc addend targeting such a chunk
             * (.altinstructions entries for do_sync_core pointed into
             * native_save_fl instead of the jmp they patch). */
            chunk_base[em->chunk] = (em->core >= 0 && obj.core_custom[em->core])
                ? obj.core_secoff[em->core] + (em->jit_off - g_cf.cores[em->core].jit_offset)
                : em->jit_off;
            continue;
        }
        X64CustomSec *cs = &obj.custom[chunk_cs[em->chunk] - 1];
        if (cs->exec) {
            uint32_t base = cs->text_size > cs->cursor ? cs->text_size : cs->cursor;
            chunk_base[em->chunk] = base;
            if (ch->len) {
                cs->text = x64grow(cs->text, &cs->text_cap, base + ch->len, 1);
                if (base > cs->text_size) memset(cs->text + cs->text_size, 0, base - cs->text_size);
                memcpy(cs->text + base, g_cf.str_pool + ch->bytes_off, ch->len);
                cs->text_size = base + ch->len;
                if (cs->cursor < cs->text_size) cs->cursor = cs->text_size;
            }
        } else {
            chunk_base[em->chunk] = cs->build.size;
            if (ch->len) {
                x64_need(&cs->build, cs->build.size + ch->len);
                memcpy(cs->build.buf + chunk_base[em->chunk],
                       g_cf.str_pool + ch->bytes_off, ch->len);
            }
        }
    }
    for (uint32_t li = 0; li < g_cf.asm_label_sym_count; li++) {
        CfAsmLabelSym *ls = &g_cf.asm_label_syms[li];
        if (ls->sym_id)
            obj.symbols[ls->sym_id].st_value = chunk_base[ls->chunk] + ls->off;
    }
    const unsigned alloc = SHF_ALLOC | SHF_WRITE;
    const unsigned rela = sizeof(Elf64_Rela);
    sec = calloc(X_COUNT + 2 * obj.ncustom + DW_SECTIONS, sizeof(*sec));
    if (!sec) cf_die(0, "cannot allocate x86-64 ELF section table");
    sec[X_TEXT] = (CfElfSectionInfo){".text", SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, 0, 0, g_cf.jit_len, 16, 0, 0, 0};
    sec[X_RODATA] = (CfElfSectionInfo){".rodata", SHT_PROGBITS, SHF_ALLOC, 0, 0, g_cf.str_used, 1, 0, 0, 0};
    sec[X_DATA] = (CfElfSectionInfo){".data", SHT_PROGBITS, alloc, 0, 0, obj.data.size, obj.data_align, 0, 0, 0};
    sec[X_BSS] = (CfElfSectionInfo){".bss", SHT_NOBITS, alloc, 0, 0, 0, 8, 0, 0, 0};
    sec[X_RELA_TEXT] = (CfElfSectionInfo){".rela.text", SHT_RELA, SHF_INFO_LINK, 0, 0,
                         obj.text_relocs_default * rela, 8, rela, X_SYMTAB, X_TEXT};
    sec[X_RELA_DATA] = (CfElfSectionInfo){".rela.data", SHT_RELA, SHF_INFO_LINK, 0, 0,
                         obj.data.nptr * rela, 8, rela, X_SYMTAB, X_DATA};
    sec[X_SYMTAB] = (CfElfSectionInfo){".symtab", SHT_SYMTAB, 0, 0, 0, 0, 8, sizeof(Elf64_Sym), X_STRTAB, obj.first_global};
    sec[X_STRTAB] = (CfElfSectionInfo){".strtab", SHT_STRTAB, 0, 0, 0, 0, 1, 0, 0, 0};
    sec[X_STACK] = (CfElfSectionInfo){".note.GNU-stack", SHT_PROGBITS, 0, 0, 0, 0, 1, 0, 0, 0};
    sec[X_TDATA] = (CfElfSectionInfo){".tdata", SHT_PROGBITS, alloc | SHF_TLS, 0, 0, obj.tls.size, obj.tls_align, 0, 0, 0};
    sec[X_TBSS] = (CfElfSectionInfo){".tbss", SHT_NOBITS, alloc | SHF_TLS, 0, 0, obj.tbss.size, obj.tbss_align, 0, 0, 0};
    sec[X_RELA_TDATA] = (CfElfSectionInfo){".rela.tdata", SHT_RELA, SHF_INFO_LINK, 0, 0,
                          obj.tls.nptr * rela, 8, rela, X_SYMTAB, X_TDATA};
    sec[X_RELA_TBSS] = (CfElfSectionInfo){".rela.tbss", SHT_RELA, SHF_INFO_LINK, 0, 0,
                         obj.tbss.nptr * rela, 8, rela, X_SYMTAB, X_TBSS};
    for (uint32_t i = 0; i < obj.ncustom; i++) {
        X64CustomSec *cs = &obj.custom[i];
        if (cs->exec) {
            sec[cs->idx] = (CfElfSectionInfo){cs->name, SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR,
                                              0, 0, cs->text_size, 16, 0, 0, 0};
        } else {
            sec[cs->idx] = (CfElfSectionInfo){cs->name, cs->is_bss ? SHT_NOBITS : SHT_PROGBITS,
                                              SHF_ALLOC | (cs->writable ? SHF_WRITE : 0),
                                              0, 0, cs->build.size, cs->align ? cs->align : 1, 0, 0, 0};
        }
        sec[cs->rela_idx] = (CfElfSectionInfo){cs->rela_name, SHT_RELA, SHF_INFO_LINK, 0, 0,
                          (cs->exec ? cs->nreloc : cs->build.nptr + cs->nreloc) * rela, 8, rela,
                          X_SYMTAB, cs->idx};
    }
    unsigned nbase = X_COUNT + 2 * obj.ncustom;
    char names[DW_SECTIONS][32];
    unsigned debug_rela[DW_SECTIONS];
    for (unsigned i = 0; i < DW_SECTIONS; i++) {
        if (!dw.section[i].count) continue;
        snprintf(names[i], sizeof(names[i]), ".rela%s", cf_dwarf_names[i]);
        debug_rela[i] = nbase;
        sec[nbase++] = (CfElfSectionInfo){names[i], SHT_RELA, SHF_INFO_LINK, 0, 0,
                                          dw.section[i].count * rela, 8, rela, X_SYMTAB, 0};
    }
    /* Leave the symbol and string tables until all imports have been seen. */
    uint32_t len = sizeof(Elf64_Ehdr);
    for (unsigned i = 1; i < nbase; i++) {
        sec[i].offset = x64align(len, sec[i].addralign);
        if (sec[i].type != SHT_NOBITS) len = sec[i].offset + sec[i].size;
    }
    uint32_t cap = x64align(len, 8);
    len = cap;
    uint8_t *file = calloc(1, cap);
    if (!file) cf_die(0, "cannot allocate x86-64 ELF object");
    if (g_cf.jit_len) memcpy(file + sec[X_TEXT].offset, g_cf.jit_buf, g_cf.jit_len);
    if (g_cf.str_used) memcpy(file + sec[X_RODATA].offset, g_cf.str_pool, g_cf.str_used);
    if (obj.data.size) memcpy(file + sec[X_DATA].offset, obj.data.buf, obj.data.size);
    for (uint32_t i = 0; i < obj.ncustom; i++) {
        X64CustomSec *cs = &obj.custom[i];
        if (cs->exec) {
            if (cs->text_size) memcpy(file + sec[cs->idx].offset, cs->text, cs->text_size);
        } else if (!cs->is_bss && cs->build.size) {
            memcpy(file + sec[cs->idx].offset, cs->build.buf, cs->build.size);
        }
    }
    x64elf_text_relocs(&obj, file, sec);
    x64elf_data_relocs(&obj, &obj.data, (Elf64_Rela *)(file + sec[X_RELA_DATA].offset));
    for (uint32_t i = 0; i < obj.ncustom; i++) {
        X64CustomSec *cs = &obj.custom[i];
        if (!cs->exec && cs->build.nptr)
            x64elf_data_relocs(&obj, &cs->build, (Elf64_Rela *)(file + sec[cs->rela_idx].offset));
    }
    if (obj.tls.size) {
        memcpy(file + sec[X_TDATA].offset, obj.tls.buf, obj.tls.size);
        x64elf_data_relocs(&obj, &obj.tls, (Elf64_Rela *)(file + sec[X_RELA_TDATA].offset));
    }
    if (obj.tbss.nptr)
        x64elf_data_relocs(&obj, &obj.tbss, (Elf64_Rela *)(file + sec[X_RELA_TBSS].offset));
    /* Inline-asm section-data relocations (altinstructions, bug table,
     * extable and text-stream branch/call fixups). */
    if (g_cf.asmsec_emitted_count) {
        uint32_t *rela_cursor = calloc(X_COUNT + 2 * obj.ncustom + DW_SECTIONS, sizeof(uint32_t));
        if (!rela_cursor) cf_die(0, "cannot allocate x86-64 asmsec reloc cursors");
        rela_cursor[X_RELA_TEXT] = text_relocs_base;
        rela_cursor[X_RELA_DATA] = obj.data.nptr;
        rela_cursor[X_RELA_TDATA] = obj.tls.nptr;
        rela_cursor[X_RELA_TBSS] = obj.tbss.nptr;
        for (uint32_t i = 0; i < obj.ncustom; i++)
            rela_cursor[obj.custom[i].rela_idx] =
                obj.custom[i].exec ? obj.custom[i].nreloc_base : obj.custom[i].build.nptr;
        /* Map chunk id -> emitted record for target resolution. */
        int32_t *chunk_emitted = malloc(g_cf.asmsec_chunk_count * sizeof(int32_t));
        if (!chunk_emitted) cf_die(0, "out of memory");
        for (uint32_t i = 0; i < g_cf.asmsec_chunk_count; i++) chunk_emitted[i] = -1;
        for (uint32_t ei = 0; ei < g_cf.asmsec_emitted_count; ei++)
            chunk_emitted[g_cf.asmsec_emitted[ei].chunk] = (int32_t)ei;
        for (uint32_t ei = 0; ei < g_cf.asmsec_emitted_count; ei++) {
            const CfAsmSecEmitted *em = &g_cf.asmsec_emitted[ei];
            const CfAsmSecChunk *ch = &g_cf.asmsec_chunks[em->chunk];
            if (!ch->nreloc) continue;
            unsigned dest_rela_idx, dest_sec_idx;
            uint32_t dest_base;
            if (ch->name_off) {
                X64CustomSec *cs = &obj.custom[chunk_cs[em->chunk] - 1];
                dest_sec_idx = cs->idx;
                dest_rela_idx = cs->rela_idx;
                dest_base = chunk_base[em->chunk];
            } else if (em->core >= 0 && obj.core_custom[em->core]) {
                X64CustomSec *cs = &obj.custom[obj.core_custom[em->core] - 1];
                dest_sec_idx = cs->idx;
                dest_rela_idx = cs->rela_idx;
                dest_base = obj.core_secoff[em->core] + (em->jit_off - g_cf.cores[em->core].jit_offset);
            } else {
                dest_sec_idx = X_TEXT;
                dest_rela_idx = X_RELA_TEXT;
                dest_base = em->jit_off;
            }
            Elf64_Rela *rp = (Elf64_Rela *)(file + sec[dest_rela_idx].offset);
            for (uint32_t ri = 0; ri < ch->nreloc; ri++) {
                const CfAsmSecReloc *r = &g_cf.asmsec_relocs[ch->reloc_start + ri];
                uint32_t sym = 0;
                unsigned type = 0;
                int64_t addend = r->addend;
                if (r->type == CF_ASMSEC_PC32_LABEL || r->type == CF_ASMSEC_ABS32_LABEL ||
                    r->type == CF_ASMSEC_ABS64_LABEL || r->type == CF_ASMSEC_PC32_BRANCH ||
                    r->type == CF_ASMSEC_ABS32S_LABEL) {
                    int32_t tei = r->target_chunk != 0xFFFFFFFFu ? chunk_emitted[r->target_chunk] : -1;
                    if (tei < 0) cf_die(0, "asm section reloc target chunk was not emitted");
                    const CfAsmSecEmitted *tem = &g_cf.asmsec_emitted[tei];
                    const CfAsmSecChunk *tch = &g_cf.asmsec_chunks[r->target_chunk];
                    if (tch->name_off) {
                        sym = obj.custom[chunk_cs[r->target_chunk] - 1].idx;
                    } else {
                        sym = tem->core >= 0 && obj.core_custom[tem->core]
                            ? obj.core_secidx[tem->core] : X_TEXT;
                    }
                    addend += (int64_t)chunk_base[r->target_chunk] + r->target_off;
                    if (r->type == CF_ASMSEC_PC32_BRANCH) addend -= 4;
                    type = r->type == CF_ASMSEC_ABS64_LABEL ? R_X86_64_64
                         : r->type == CF_ASMSEC_ABS32S_LABEL ? R_X86_64_32S
                         : r->type == CF_ASMSEC_ABS32_LABEL ? R_X86_64_32
                         : R_X86_64_PC32;
                } else if (r->type == CF_ASMSEC_ABS64_STRING) {
                    sym = X_RODATA;
                    addend += r->sym_id;
                    type = R_X86_64_64;
                } else if (r->sym_kind == CF_ASMSEC_SYM_STRING) {
                    sym = X_RODATA;
                    addend += r->sym_id;
                    type = r->type == CF_ASMSEC_PC32_STRING ? R_X86_64_PC32
                         : r->type == CF_ASMSEC_PC64_STRING ? R_X86_64_PC64
                         : r->type == CF_ASMSEC_ABS32_STRING ? R_X86_64_32
                         : R_X86_64_64;
                } else if (r->type == CF_ASMSEC_PC32_IRLABEL ||
                           r->type == CF_ASMSEC_PC32_IRBRANCH ||
                           r->type == CF_ASMSEC_PC64_IRLABEL ||
                           r->type == CF_ASMSEC_ABS32_IRLABEL ||
                           r->type == CF_ASMSEC_ABS64_IRLABEL) {
                    /* asm-goto C label: relocate against its section with
                     * the label's in-section offset as the addend base. */
                    if (!g_cf.asmsec_lbl_off || r->sym_id >= g_cf.asmsec_lbl_cap)
                        cf_die(0, "asm goto label offset unavailable");
                    uint32_t ljit = g_cf.asmsec_lbl_off[r->sym_id];
                    int32_t owner = -1;
                    uint32_t best = 0;
                    for (uint32_t i = 0; i < g_cf.core_count; i++) {
                        uint32_t co = g_cf.cores[i].jit_offset;
                        if (co != UINT32_MAX && co <= ljit && (owner < 0 || co >= best)) {
                            owner = (int32_t)i;
                            best = co;
                        }
                    }
                    if (owner < 0) cf_die(0, "asm goto label outside any function");
                    if (obj.core_custom[owner]) {
                        sym = obj.core_secidx[owner];
                        addend += (int64_t)obj.core_secoff[owner] + (ljit - best);
                    } else {
                        sym = X_TEXT;
                        addend += ljit;
                    }
                    /* PC32 branch displacements are relative to the end of
                     * the 4-byte field: the addend carries the usual -4. */
                    if (r->type == CF_ASMSEC_PC32_IRBRANCH) addend -= 4;
                    type = (r->type == CF_ASMSEC_PC32_IRLABEL || r->type == CF_ASMSEC_PC32_IRBRANCH) ? R_X86_64_PC32
                         : r->type == CF_ASMSEC_PC64_IRLABEL ? R_X86_64_PC64
                         : r->type == CF_ASMSEC_ABS64_IRLABEL ? R_X86_64_64
                         : R_X86_64_32;
                } else {
                    if (r->sym_kind == CF_ASMSEC_SYM_PARAM)
                        cf_die(0, "asm data directive references a runtime value that is not a symbol (inlining required)");
                    /* By-name symbol (sym_kind 0xFF) or numeric kinds. */
                    const char *nm = g_cf.str_pool + r->sym_id;
                    if (r->sym_kind == 0xFF) {
                        for (uint32_t i = 0; i < g_cf.core_count && !sym; i++)
                            if (obj.cores[i] &&
                                !strcmp((const char *)obj.strings + obj.symbols[obj.cores[i]].st_name, nm))
                                sym = obj.cores[i];
                        for (uint32_t i = 0; i < g_cf.global_count && !sym; i++) {
                            uint32_t def = cf_global_definition(i);
                            if (obj.globals[def] &&
                                !strcmp((const char *)obj.strings + obj.symbols[obj.globals[def]].st_name, nm))
                                sym = obj.globals[def];
                        }
                        if (!sym)
                            for (uint32_t i = 0; i < g_cf.extern_count; i++)
                                if (!strcmp(x64_extern_name(&g_cf.externs[i]), nm)) {
                                    sym = x64elf_extern(&obj, i);
                                    break;
                                }
                        if (!sym) {
                            /* defined only in an assembly file of this build
                             * (e.g. this_cpu_cmpxchg16b_emu in cmpxchg16b_emu.S):
                             * emit an undefined reference for the final link. */
                            for (uint32_t i = obj.first_global; i < obj.nsym && !sym; i++)
                                if (!strcmp((const char *)obj.strings + obj.symbols[i].st_name, nm))
                                    sym = i;
                            if (!sym)
                                sym = x64elf_symbol(&obj, nm, SHN_UNDEF, STB_GLOBAL,
                                                    STT_NOTYPE, VIS_DEFAULT, 0, 0);
                        }
                    } else if (r->sym_kind == CF_ASMSEC_SYM_CORE) {
                        sym = obj.cores[r->sym_id];
                    } else if (r->sym_kind == CF_ASMSEC_SYM_GLOBAL) {
                        sym = obj.globals[cf_global_definition(r->sym_id)];
                    } else if (r->sym_kind == CF_ASMSEC_SYM_EXTERN) {
                        sym = x64elf_extern(&obj, r->sym_id);
                    }
                    if (!sym) cf_die(0, "asm section reloc references unknown symbol '%s'", nm);
                    type = r->type == CF_ASMSEC_ABS64_SYM ? R_X86_64_64
                         : r->type == CF_ASMSEC_PC32_SYM ? R_X86_64_PC32
                         : r->type == CF_ASMSEC_PC64_SYM ? R_X86_64_PC64
                         : R_X86_64_32;
                }
                if (!sym) cf_die(0, "missing asm section reloc symbol");
                uint32_t cur = rela_cursor[dest_rela_idx]++;
                rp[cur] = (Elf64_Rela){dest_base + r->off, ELF64_R_INFO(sym, type), addend};
                (void)dest_sec_idx;
            }
        }
        free(chunk_emitted);
        free(rela_cursor);
    }
    free(chunk_cs);
    free(chunk_base);
    for (unsigned i = 0; CF_DEBUG && i < DW_SECTIONS; i++) {
        obj.symbols[debug_sym + i].st_shndx = nbase + i;
        DwarfSection *s = &dw.section[i];
        if (!s->count) continue;
        CfElfSectionInfo *r = &sec[debug_rela[i]];
        r->info = nbase + i;
        Elf64_Rela *rel = (Elf64_Rela *)(file + r->offset);
        for (unsigned j = 0; j < s->count; j++) {
            DwarfRef ref = s->refs[j];
            bool code = ref.target == DW_TEXT;
            uint32_t sym = code ? X_TEXT : debug_sym + ref.target;
            unsigned type = code ? R_X86_64_64 : R_X86_64_32;
            uint32_t addend = code ? g_cf.cores[ref.core].jit_offset + ref.addend : 0;
            if (code && obj.core_custom[ref.core]) {
                sym = obj.core_secidx[ref.core];
                addend = obj.core_secoff[ref.core] + ref.addend;
            }
            rel[j] = (Elf64_Rela){ref.offset, ELF64_R_INFO(sym, type), addend};
            if (code) cf_dwarf_patch(s, ref.offset, 0, 8);
        }
    }
    sec[X_SYMTAB].size = obj.nsym * sizeof(Elf64_Sym);
    sec[X_SYMTAB].offset = x64append(&file, &len, &cap, obj.symbols, sec[X_SYMTAB].size);
    sec[X_STRTAB].size = obj.length;
    sec[X_STRTAB].offset = x64append(&file, &len, &cap, obj.strings, obj.length);
    Elf64_Ehdr hdr = {
        .e_ident = {ELFMAG0, ELFMAG1, ELFMAG2, ELFMAG3, ELFCLASS64, ELFDATA2LSB, EV_CURRENT, cf_elf_osabi_byte()},
        .e_type = ET_REL, .e_machine = EM_X86_64, .e_version = EV_CURRENT,
        .e_ehsize = sizeof(Elf64_Ehdr), .e_shentsize = sizeof(Elf64_Shdr)
    };
    size_t size = len;
    cf_dwarf_elf_append(CF_DEBUG ? &dw : NULL, &file, &size, sec, nbase, true, false,
                        &hdr.e_shoff, &hdr.e_shnum, &hdr.e_shstrndx);
    memcpy(file, &hdr, sizeof(hdr));
    ok = cf_write_file(path, file, size);
    if (!ok) fprintf(stderr, "cfabric: cannot write '%s'\n", path);
    free(file);
done:
    cf_dwarf_free(&dw);
    free(sec);
    free(obj.symbols); free(obj.strings); free(obj.cores); free(obj.sym_ht);
    free(obj.data.buf); free(obj.data.ptrs); free(obj.tls.buf); free(obj.tls.ptrs);
    free(obj.tbss.buf); free(obj.tbss.ptrs);
    for (uint32_t i = 0; i < obj.ncustom; i++) {
        free(obj.custom[i].rela_name); free(obj.custom[i].text);
        free(obj.custom[i].build.buf); free(obj.custom[i].build.ptrs);
    }
    free(obj.custom);
    free(obj.core_secidx); free(obj.core_secoff); free(obj.core_custom);
    free(obj.glob_secidx); free(obj.glob_secoff); free(obj.glob_custom);
    free(obj.core_order); free(obj.glob_order);
    return ok ? 0 : 1;
}

/* --- x86-64 Mach-O object and linked images ----------------------------- */
static void mo_put32be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
typedef struct {
    char *name;
    uint32_t off;
    uint8_t type, sect;
} MoSymbol;

typedef struct {
    MoSymbol *data;
    uint32_t count, capacity;
    CfNames undefined;
} MoSymbols;

static uint32_t mo_symbol(MoSymbols *table, const char *name, bool literal,
                          uint8_t type, uint8_t sect, uint32_t off) {
    char buf[CF_IDENT_SIZE + 4];
    if (!literal && strncmp(name, "cf.", 3) && strncmp(name, ".L", 2)) {
        snprintf(buf, sizeof(buf), "_%s", name);
        name = buf;
    }
    if (!sect) {
        uint32_t id = cf_names_find(&table->undefined, 0, cf_str_cstr(name));
        if (id != UINT32_MAX) return id;
    }
    table->data = x64grow(table->data, &table->capacity, table->count + 1, sizeof(MoSymbol));
    uint32_t id = table->count++;
    table->data[id] = (MoSymbol){x64strdup(name), off, type, sect};
    if (!sect) cf_names_add(&table->undefined, 0, table->data[id].name, id);
    return id;
}

typedef struct {
    uint32_t space, off, original;
} MoAddress;

static int mo_compare_address(const void *ap, const void *bp) {
    const MoAddress *a = ap, *b = bp;
    if (a->space != b->space) return a->space < b->space ? -1 : 1;
    if (a->off != b->off) return a->off < b->off ? -1 : 1;
    /* Upper bound should select the first definition among aliases. */
    return (a->original < b->original) - (a->original > b->original);
}

static uint32_t mo_owner(const MoAddress *order, uint32_t n, uint32_t space, uint32_t off) {
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const MoAddress *a = &order[mid];
        if (a->space < space || (a->space == space && a->off <= off)) lo = mid + 1;
        else hi = mid;
    }
    return lo && order[lo - 1].space == space ? order[lo - 1].original : UINT32_MAX;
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

static bool mo_has_tls(const X64Agg *agg) {
    for (uint32_t i = 0; i < agg->nsym; i++)
        if (agg->sym[i].is_tls) return true;
    for (uint32_t i = 0; i < agg->nref; i++)
        if (agg->refs[i].tls) return true;
    return false;
}

int cf_x64_write_macho_object(const char *path) {
    X64Agg agg;
    memset(&agg, 0, sizeof(agg));
    if (x64_snapshot_unit(&agg)) { x64_free_agg(&agg); return 1; }
    if (mo_has_tls(&agg)) {
        fprintf(stderr, "cfabric: TLS is unsupported in x86-64 Mach-O relocatable objects\n");
        x64_free_agg(&agg);
        return 1;
    }
    x64_index_symbols(&agg, false);
    /* Symbol table: statics/locals first, then external definitions, then
     * undefined imports. */
    MoSymbols table = {0};
    uint32_t *agg_sym_idx = calloc(agg.nsym ? agg.nsym : 1, sizeof(*agg_sym_idx));
    MoAddress *order = calloc(agg.nsym ? agg.nsym : 1, sizeof(*order));
    if (!agg_sym_idx || !order) cf_die(0, "out of memory");
    for (uint32_t pass = 0; pass < 2; pass++) {
        for (uint32_t i = 0; i < agg.nsym; i++) {
            const X64Sym *s = &agg.sym[i];
            if (s->is_static != (pass == 0)) continue;
            agg_sym_idx[i] = mo_symbol(&table, s->name, false, s->is_static ? 0x0e : 0x0f,
                                        s->is_code ? 1 : 3, s->offset);
            order[i] = (MoAddress){s->is_code ? 0u : 1u, s->offset, i};
        }
    }
    qsort(order, agg.nsym, sizeof(*order), mo_compare_address);

    /* Local relocations use the target address in the original object.
     * The linker adjusts it by the change in each section's address. */
    uint32_t addr = 0;
    uint64_t sec_addr[4] = {0};
    uint32_t sec_size[4] = {agg.code_len, agg.str_len, agg.data_len, 0};
    uint32_t sec_align[4] = {4, 0, 3, 3};
    for (uint32_t i = 0; i < 4; i++) {
        addr = x64align(addr, 1u << sec_align[i]);
        sec_addr[i] = addr;
        addr += sec_size[i];
    }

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
                rel.sym = mo_symbol(&table, r->name, r->literal, 1, 0, 0);
                rel.type = 3; /* GOT_LOAD */
            }
        } else if (r->space == 2) {
            rel.ext = 0; rel.sym = 2; /* __const section */
            rel.type = 1;
        } else {
            uint32_t sid = mo_owner(order, agg.nsym, r->space, r->target);
            if (sid != UINT32_MAX) {
                rel.sym = agg_sym_idx[sid]; rel.type = 1;
                /* addend is encoded in the instruction displacement */
                uint32_t owner_off = agg.sym[sid].offset;
                x64put32(code + r->off + 3, r->target - owner_off);
            } else {
                rel.ext = 0; rel.sym = r->space == 0 ? 1 : 3;
                rel.type = 1;
            }
        }
        if (!rel.ext)
            x64put32(code + rel.addr, (uint32_t)sec_addr[rel.sym - 1] + r->target - (rel.addr + 4));
        trel = x64grow(trel, &ctr, ntr + 1, sizeof(*trel));
        trel[ntr++] = rel;
    }
    for (uint32_t i = 0; i < agg.nptr; i++) {
        X64Ptr *p = &agg.ptr[i];
        if (p->off + 8 > agg.data_len) continue;
        MoRel rel = {p->off, 0, 0, 3, 1, 0};
        if (p->space == 3) {
            int sid = x64_lookup(&agg, p->name);
            rel.sym = sid >= 0 ? agg_sym_idx[sid] : mo_symbol(&table, p->name, p->literal, 1, 0, 0);
        } else if (p->space == 2) {
            rel.ext = 0; rel.sym = 2;
        } else {
            uint32_t sid = mo_owner(order, agg.nsym, p->space, p->target);
            if (sid != UINT32_MAX) {
                rel.sym = agg_sym_idx[sid];
                uint32_t owner_off = agg.sym[sid].offset;
                x64put64(data + p->off, (uint64_t)(p->target - owner_off) + (uint64_t)p->addend);
            } else {
                rel.ext = 0; rel.sym = p->space == 0 ? 1 : 3;
            }
        }
        if (!rel.ext)
            x64put64(data + rel.addr, sec_addr[rel.sym - 1] + p->target + (uint64_t)p->addend);
        drel = x64grow(drel, &cdr, ndr + 1, sizeof(*drel));
        drel[ndr++] = rel;
    }
    free(order);
    free(agg_sym_idx);
    cf_names_free(&table.undefined);
    MoSymbol *sym = table.data;
    uint32_t nsym = table.count;

    /* Section layout inside the object. */
    uint32_t first = 32 + 72 + 4 * 80 + 24 + 24 + 80;
    uint32_t sec_off[4] = {0};
    const char *sect_names[4] = {"__text", "__const", "__data", "__bss"};
    const char *seg_names[4] = {"__TEXT", "__TEXT", "__DATA", "__DATA"};
    uint32_t sec_flags[4] = {0x80000400u, 0, 0, 0};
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
    for (uint32_t i = 0; i < nsym; i++) strsize += (uint32_t)strlen(sym[i].name) + 1;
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
        x64put32(file + symoff + i * 16, spos);
        uint8_t *p = file + symoff + i * 16;
        uint8_t type = sym[i].type;
        uint64_t val = 0;
        if (sym[i].sect == 1 || sym[i].sect == 3)
            val = sec_addr[sym[i].sect - 1] + sym[i].off;
        p[4] = type;
        p[5] = sym[i].sect;
        x64put16(p + 6, 0);
        x64put64(p + 8, val);
        spos += (uint32_t)n;
    }
    FILE *out = fopen(path, "wb");
    bool ok = out && fwrite(file, 1, total, out) == total && fclose(out) == 0;
    if (!ok) fprintf(stderr, "cfabric: cannot write '%s'\n", path);
    free(file); free(code); free(data); free(trel); free(drel);
    for (uint32_t i = 0; i < nsym; i++) free(sym[i].name);
    free(sym);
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

/* Export trie for x86-64 images. */
typedef struct MoTrie { struct MoTrie *child, *sibling; char ch; bool term, tls; uint64_t addr; uint64_t off; } MoTrie;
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
    if (n->term) { MoBuf t = {0}; mo_uleb(&t, n->tls ? 1u : 0u); mo_uleb(&t, n->addr); mo_uleb(out, t.len);
                   mo_buf(out, t.p, t.len); free(t.p); }
    else mo_u8(out, 0);
    uint32_t cnt = 0;
    for (MoTrie *c = n->child; c; c = c->sibling) cnt++;
    mo_uleb(out, cnt);
    for (MoTrie *c = n->child; c; c = c->sibling) { mo_u8(out, (uint8_t)c->ch); mo_u8(out, 0); mo_uleb(out, c->off); }
    for (MoTrie *c = n->child; c; c = c->sibling) mo_trie_node(c, out, changed);
}

static bool mo_check_tls_target(const X64Agg *agg, int sid, const char *name, bool tls) {
    bool defined_tls = sid >= 0 && agg->sym[sid].is_tls;
    if (defined_tls == tls) return true;
    if (tls)
        fprintf(stderr, "cfabric: no x86-64 Mach-O TLS definition for '%s'\n", name);
    else
        fprintf(stderr, "cfabric: non-TLS reference to x86-64 Mach-O TLS symbol '%s'\n", name);
    return false;
}

static int x64_macho_image(X64Agg *agg, const char *path, const char *identifier,
                           bool dylib, const char *install_name) {
    if (!dylib && !agg->has_main) { fprintf(stderr, "cfabric: --exe requires main()\n"); return 1; }
    if (dylib && mo_has_tls(agg)) {
        fprintf(stderr, "cfabric: TLS is unsupported in x86-64 Mach-O dylibs\n");
        return 1;
    }
    if (!x64_index_symbols(agg, true)) return 1;
    /* Each TLS definition, including a file-local one, has a descriptor. */
    uint32_t ntls = 0;
    for (uint32_t i = 0; i < agg->nsym; i++) {
        X64Sym *s = &agg->sym[i];
        if (!s->is_tls) continue;
        s->tlv_off = ntls++ * 24u;
    }
    X64Imports imports = {0};
    for (uint32_t i = 0; i < agg->nref; i++) {
        X64Ref *r = &agg->refs[i];
        if (r->space != 3) continue;
        int sid = x64_lookup(agg, r->name);
        if (!mo_check_tls_target(agg, sid, r->name, r->tls)) return 1;
        if (r->tls) {
            /* Match the symbol-index reference used for local TLS. */
            r->space = 4;
            r->target = (uint32_t)sid;
            continue;
        }
        if (sid >= 0) { r->space = agg->sym[sid].is_code ? 0 : 1; r->target = agg->sym[sid].offset; }
        else r->target = x64_import_add(&imports, r->name);
    }
    for (uint32_t i = 0; i < agg->nptr; i++) {
        X64Ptr *p = &agg->ptr[i];
        if (p->space != 3) continue;
        int sid = x64_lookup(agg, p->name);
        if (!mo_check_tls_target(agg, sid, p->name, false)) return 1;
        if (sid >= 0) { p->space = agg->sym[sid].is_code ? 0 : 1; p->target = agg->sym[sid].offset; }
        else { fprintf(stderr, "cfabric: imported data pointer '%s' is not supported in Mach-O\n", p->name); return 1; }
    }
    int exit_imp = dylib ? -1 : (int)x64_import_add(&imports, "exit");
    uint32_t nimports = imports.count;
    uint32_t nexports;
    X64Export *exports = x64_exports(agg, true, &nexports);
    const char *ident = identifier ? identifier : "a.out";
    const char *idname = install_name ? install_name : ident;
    uint32_t idpad = (uint32_t)x64align((uint32_t)strlen(idname) + 1, 8);
    uint32_t cmds_size = dylib ? (808u + idpad) : 912u + (ntls ? 160u : 0u);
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
    uint32_t tls_align = agg->tls_align > 8u ? agg->tls_align : 8u;
    uint32_t tv_rel = x64align(data_rel + data_size, 8);
    uint32_t td_rel = x64align(tv_rel + ntls * 24u, tls_align);
    uint32_t tbss_base = x64align(agg->tdata_len, tls_align);
    uint32_t td_size = tbss_base + agg->tbss_size;
    uint32_t data_filesize = x64align(td_rel + td_size, 0x1000u);
    if (!data_filesize) data_filesize = 0x1000u;
    uint32_t data_vmsize = data_filesize;
    uint64_t base = dylib ? 0 : 0x100000000ULL;
    uint64_t code_va = base + text_off;
    uint64_t const_va = base + const_off;
    uint64_t entry_va = code_va + entry_rel;
    uint64_t data_va = base + data_off;
    uint64_t got_va = data_va;
    uint64_t globals_va = data_va + data_rel;
    uint64_t tlv_va = data_va + tv_rel;

    /* Bind/rebase buffers. */
    uint32_t data_seg = dylib ? 1 : 2;
    MoBuf bind = {0}, rebase = {0};
    for (uint32_t i = 0; i < nimports; i++) {
        char sym[CF_IDENT_SIZE + 2];
        snprintf(sym, sizeof(sym), "_%s", imports.names[i]);
        mo_u8(&bind, 0x11); mo_u8(&bind, 0x40);
        mo_buf(&bind, sym, strlen(sym) + 1);
        mo_u8(&bind, 0x51); mo_u8(&bind, (uint8_t)(0x70 | (data_seg & 0xf)));
        mo_uleb(&bind, i * 8u);
        mo_u8(&bind, 0x90);
    }
    if (ntls) {
        mo_u8(&bind, 0x11); mo_u8(&bind, 0x40);
        mo_buf(&bind, "__tlv_bootstrap", sizeof("__tlv_bootstrap"));
        mo_u8(&bind, 0x51);
        for (uint32_t i = 0; i < ntls; i++) {
            mo_u8(&bind, (uint8_t)(0x70 | data_seg));
            mo_uleb(&bind, tv_rel + i * 24u);
            mo_u8(&bind, 0x90);
        }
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
    if (dylib || ntls) {
        MoTrie root = {0};
        for (uint32_t i = 0; i < nexports; i++) {
            char nm[CF_IDENT_SIZE + 2];
            snprintf(nm, sizeof(nm), "_%s", exports[i].name);
            MoTrie *n = &root;
            for (const char *q = nm; *q; q++) n = mo_trie_insert(n, *q);
            n->term = true;
            n->tls = exports[i].is_tls;
            uint64_t start = n->tls ? tlv_va : exports[i].is_code ? code_va : globals_va;
            n->addr = start + exports[i].offset - base;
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
        uint64_t start = exports[i].is_tls ? tlv_va : exports[i].is_code ? code_va : globals_va;
        x64put32((uint8_t[4]){0}, 0); /* placeholder */
        MoBuf tmp = {0}; uint8_t b[16] = {0};
        x64put32(b, sx); b[4] = 0x0f; b[5] = (uint8_t)(exports[i].is_tls ? 5 : exports[i].is_code ? 1 : 4);
        x64put64(b + 8, start + exports[i].offset);
        mo_buf(&nlist, b, 16);
        free(tmp.p);
    }
    for (uint32_t i = 0; i < nimports; i++) {
        char nm[CF_IDENT_SIZE + 2];
        snprintf(nm, sizeof(nm), "_%s", imports.names[i]);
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
    /* The template combines initialized bytes and a zero-filled tail. The
     * loader supplies the first two words of each 24-byte descriptor. */
    if (agg->tdata_len) memcpy(file + data_off + td_rel, agg->tdata, agg->tdata_len);
    for (uint32_t i = 0; i < agg->nsym; i++) {
        const X64Sym *s = &agg->sym[i];
        if (!s->is_tls) continue;
        uint64_t off = s->offset + (s->is_tbss ? tbss_base : 0);
        x64put64(file + data_off + tv_rel + s->tlv_off + 16, off);
    }
    /* Patch refs. */
    for (uint32_t i = 0; i < agg->nref; i++) {
        X64Ref *r = &agg->refs[i];
        if (r->off + 7 > agg->code_len) continue;
        uint64_t target_va; bool got = false;
        if (r->space == 0) target_va = code_va + r->target;
        else if (r->space == 1) target_va = globals_va + r->target;
        else if (r->space == 2) target_va = const_va + r->target;
        else if (r->space == 4) target_va = tlv_va + agg->sym[r->target].tlv_off;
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
    mo_segment_header(c, "__DATA", data_va, data_vmsize, data_off, data_filesize, 3, 3, ntls ? 4 : 2); c += 72;
    mo_section_header(c, "__got", "__DATA", got_va, got_size, data_off, 3, 0x6u); c += 80;
    mo_section_header(c, "__data", "__DATA", globals_va, data_size, data_off + data_rel, 3, 0); c += 80;
    if (ntls) {
        uint32_t align_log = 0;
        while ((1u << align_log) < tls_align) align_log++;
        mo_section_header(c, "__thread_vars", "__DATA", tlv_va, ntls * 24u,
                          data_off + tv_rel, 3, 0x13); c += 80;
        mo_section_header(c, "__thread_data", "__DATA", data_va + td_rel, td_size,
                          data_off + td_rel, align_log, 0x11); c += 80;
    }
    mo_segment_header(c, "__LINKEDIT", linkedit_va, x64align((uint32_t)linkedit_filesize, 0x1000u),
                      linkedit_off, linkedit_filesize, 1, 1, 0); c += 72;
    /* LC_DYLD_INFO_ONLY */
    x64put32(c, 0x80000022u); x64put32(c + 4, 48);
    x64put32(c + 8, (uint32_t)rebase_off); x64put32(c + 12, (uint32_t)rebase.len);
    x64put32(c + 16, (uint32_t)bind_off); x64put32(c + 20, (uint32_t)bind.len);
    x64put32(c + 24, 0); x64put32(c + 28, 0);
    x64put32(c + 32, 0); x64put32(c + 36, 0);
    x64put32(c + 40, exptrie.len ? (uint32_t)export_off : 0u);
    x64put32(c + 44, (uint32_t)exptrie.len);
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
    x64put32(file + 24, (dylib ? 0x00100085u : 0x00000085u) |
                        (ntls ? 0x00800000u : 0u)); /* MH_HAS_TLV_DESCRIPTORS */
    x64put32(file + 28, 0);
    uint8_t *sig2 = NULL;
    uint32_t sig2_size = mo_codesign(file, sig_off, text_sec_size, ident, &sig2);
    if (sig2_size != sig_size) { fprintf(stderr, "Mach-O x64 signature size mismatch\n"); return 1; }
    memcpy(file + sig_off, sig2, sig2_size);
    free(sig); free(sig2);
    FILE *out = fopen(path, "wb");
    bool ok = out && fwrite(file, 1, (size_t)file_size, out) == (size_t)file_size && fclose(out) == 0;
    if (!ok) fprintf(stderr, "cfabric: cannot write '%s'\n", path);
    free(file); free(exports); free(rebase.p); free(bind.p); free(exptrie.p);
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
    if (shared) g_cf.cli_flags |= CLI_PIC | CLI_SHARED;
    for (int i = 0; i < count; i++) {
        CfLanguage language = cf_link_source_language(paths[i]);
        const char *src = cf_load_source(paths[i]);
        if (!src) { fprintf(stderr, "%s\n", g_cf.last_err); x64_free_agg(&agg); g_cf.cli_flags = saved; return 1; }
        cf_frontend_compile(language, src, paths[i]);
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
