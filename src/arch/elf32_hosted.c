/* Self-contained hosted ELF32 executables for ARM32, RV32, PPC32, MIPS32 and
 * OpenRISC.  Each 32-bit backend emits relocatable object code in object mode
 * with an arch-specific fixup table; this module snapshots a translation unit
 * (or merges several), resolves internal/external references, and writes a
 * dynamically linked ET_EXEC image without any external linker. */
#include "cfabric_ir.h"
#include "arch/object.h"
#include "arch/arm32_enc.h"
#include "frontend/frontend.h"
#include "util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum {
    HF_CALL, HF_ABS_WORD, HF_ABS_PAIR, HF_ABS_MOVW
};
enum { H_CODE = 0, H_DATA = 1, H_STR = 2, H_EXT = 3, H_TLS = 4 };

typedef struct {
    uint32_t off;
    uint8_t  kind, space, is_var;
    uint32_t target;
    int64_t  addend;
    char    *name;
} H32Fix;

typedef struct {
    uint32_t off;
    uint8_t  space, width, init_kind, is_var;
    uint32_t target;
    int64_t  addend;
    char    *name;
} H32Ptr;

typedef struct {
    char    *name;
    uint8_t  is_code, is_static, is_export, is_tls, tls_protected;
    uint32_t offset;
    uint32_t tls_slot;   /* GOT word index, UINT32_MAX when unused */
} H32Sym;

typedef struct {
    uint8_t *code; uint32_t code_len, code_cap;
    uint8_t *data; uint32_t data_len, data_cap;
    uint8_t *tls;  uint32_t tls_size;
    uint8_t *str;  uint32_t str_len, str_cap;
    H32Fix *fix; uint32_t nfix, fix_cap;
    H32Ptr *ptr; uint32_t nptr, ptr_cap;
    H32Sym *sym; uint32_t nsym, sym_cap;
    uint32_t *inits; uint32_t ninits, init_cap;
    uint32_t main_off;
    bool has_main;
} H32Agg;

typedef struct { uint8_t *buf; uint32_t size, cap, cursor;
                 uint8_t *tls; uint32_t tls_size, tls_cap;
                 bool active;
                 H32Ptr *ptrs; uint32_t nptr, cap_ptr; } H32Data;

static void *h32grow(void *p, uint32_t *cap, uint32_t need, size_t item) {
    if (need <= *cap) return p;
    uint32_t n = *cap ? *cap : 16;
    while (n < need) n *= 2;
    void *q = realloc(p, (size_t)n * item);
    if (!q) cf_die(0, "cannot allocate ELF32 hosted buffer");
    *cap = n;
    return q;
}
static uint32_t h32append(uint8_t **buf, uint32_t *len, uint32_t *cap,
                          const void *src, uint32_t n) {
    *buf = h32grow(*buf, cap, *len + n, 1);
    uint32_t at = *len;
    if (n) memcpy(*buf + at, src, n);
    *len += n;
    return at;
}
static uint32_t h32align(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }
static void h32put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void h32put32be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static uint32_t h32get32(uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint32_t h32get32be(uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}
static char *h32strdup(const char *s) {
    size_t n = strlen(s ? s : "") + 1;
    char *r = malloc(n);
    if (!r) cf_die(0, "out of memory");
    memcpy(r, s ? s : "", n);
    return r;
}
static bool h32_big_endian(void) {
    return g_cf.target_arch == ARCH_PPC32 || g_cf.target_arch == ARCH_MIPS32 ||
           g_cf.target_arch == ARCH_OR1K;
}
static void h32e16(uint8_t *p, uint16_t v) {
    if (h32_big_endian()) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
    else { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
}
static void h32e32(uint8_t *p, uint32_t v) {
    if (h32_big_endian()) h32put32be(p, v);
    else h32put32(p, v);
}

static void h32_need(H32Data *d, uint32_t limit) {
    if (limit <= d->size) return;
    d->buf = realloc(d->buf, limit ? limit : 1);
    if (!d->buf) cf_die(0, "cannot allocate ELF32 data");
    memset(d->buf + d->size, 0, limit - d->size);
    d->size = limit;
}
static void h32_tls_need(H32Data *d, uint32_t limit) {
    if (limit <= d->tls_cap) return;
    uint32_t cap = d->tls_cap ? d->tls_cap : 64;
    while (cap < limit) cap *= 2;
    uint8_t *p = realloc(d->tls, cap);
    if (!p) cf_die(0, "cannot allocate ELF32 TLS template");
    memset(p + d->tls_cap, 0, cap - d->tls_cap);
    d->tls = p; d->tls_cap = cap;
}
static void h32d_begin(void *ctx, const GlobalVar *var, bool initialized) {
    H32Data *d = ctx; (void)initialized;
    d->cursor = var->data_off;
    d->active = var->thread_local;
    if (d->active) {
        h32_tls_need(d, d->cursor);
        if (d->cursor > d->tls_size) d->tls_size = d->cursor;
    } else h32_need(d, d->cursor);
}
static void h32d_zeros(void *ctx, uint32_t count) {
    H32Data *d = ctx;
    if (d->active) {
        h32_tls_need(d, d->cursor + count);
        if (d->cursor + count > d->tls_size) d->tls_size = d->cursor + count;
        memset(d->tls + d->cursor, 0, count);
    } else h32_need(d, d->cursor + count);
    d->cursor += count;
}
static void h32d_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    H32Data *d = ctx;
    if (d->active) {
        h32_tls_need(d, d->cursor + count);
        if (bytes) memcpy(d->tls + d->cursor, bytes, count);
        else memset(d->tls + d->cursor, 0, count);
        if (d->cursor + count > d->tls_size) d->tls_size = d->cursor + count;
    } else {
        h32_need(d, d->cursor + count);
        if (bytes) memcpy(d->buf + d->cursor, bytes, count);
    }
    d->cursor += count;
}
static void h32d_pointer(void *ctx, const GlobalInit *init) {
    H32Data *d = ctx;
    if (d->active) cf_die(0, "pointer initializers in ELF32 TLS variables are not supported yet");
    uint32_t width = cf_mem_width(init->mem_kind);
    h32_need(d, d->cursor + width);
    d->ptrs = h32grow(d->ptrs, &d->cap_ptr, d->nptr + 1, sizeof(*d->ptrs));
    d->ptrs[d->nptr++] = (H32Ptr){d->cursor, 0, (uint8_t)width,
                                  (uint8_t)init->sym_kind, 0, init->sym_id,
                                  init->val, NULL};
    d->cursor += width;
}
static void h32d_static_bss(void *ctx, uint32_t size) { (void)ctx; (void)size; }
static const CfObjectGlobals h32_data_writer = {
    h32d_begin, h32d_zeros, h32d_bytes, h32d_pointer, NULL, h32d_static_bss
};
static const char *h32_extern_name(const ExternFn *ef) {
    return ef->asm_label ? g_cf.str_pool + ef->asm_label - 1 : ef->name;
}

static void h32_addfix(H32Agg *agg, uint32_t off, uint8_t kind, uint8_t space,
                       uint32_t target, int64_t addend, char *name) {
    agg->fix = h32grow(agg->fix, &agg->fix_cap, agg->nfix + 1, sizeof(*agg->fix));
    agg->fix[agg->nfix++] = (H32Fix){off, kind, space, 0, target, addend, name};
}
static void h32_addfix_ext(H32Agg *agg, uint32_t off, uint8_t kind, uint32_t ext_id,
                           const ExternFn *ef) {
    h32_addfix(agg, off, kind, H_EXT, 0, 0, h32strdup(h32_extern_name(ef)));
    agg->fix[agg->nfix - 1].is_var = ef->is_var ? 1 : 0;
    (void)ext_id;
}

static int h32_snapshot(H32Agg *agg) {
    H32Data xd = {0};
    h32_need(&xd, g_cf.data_used);
    if (!cf_object_write_globals(&xd, &h32_data_writer)) {
        free(xd.buf); free(xd.ptrs); return 1;
    }
    uint32_t code_base = h32append(&agg->code, &agg->code_len, &agg->code_cap,
                                   g_cf.jit_buf, g_cf.jit_len);
    uint32_t str_base = h32append(&agg->str, &agg->str_len, &agg->str_cap,
                                  g_cf.str_pool, g_cf.str_used);
    uint32_t data_base = h32append(&agg->data, &agg->data_len, &agg->data_cap,
                                   xd.buf, xd.size);

    uint32_t first_fix = agg->nfix;
    int arch = g_cf.target_arch;
    if (arch == ARCH_ARM32) {
        for (uint32_t i = 0; i < cf_arm32_fixup_count(); i++) {
            uint32_t off, kind, target;
            cf_arm32_fixup_get(i, &off, &kind, &target);
            uint32_t o = code_base + off;
            switch (kind) {
            case CF_ARM32_FIX_BRANCH:
            case CF_ARM32_FIX_LABEL_ADDR:
            case CF_ARM32_FIX_SWITCH_ENTRY:
                break;
            case CF_ARM32_FIX_CORE_CALL:
                h32_addfix(agg, o, HF_CALL, H_CODE,
                           code_base + g_cf.cores[target].jit_offset, 0, NULL);
                break;
            case CF_ARM32_FIX_EXTERN_CALL:
                h32_addfix_ext(agg, o, HF_CALL, target, &g_cf.externs[target]);
                break;
            case CF_ARM32_FIX_OBJ_GLOB:
                h32_addfix(agg, o, HF_ABS_WORD, H_DATA, data_base + target, 0, NULL);
                break;
            case CF_ARM32_FIX_OBJ_STR:
                h32_addfix(agg, o, HF_ABS_WORD, H_STR, str_base + target, 0, NULL);
                break;
            case CF_ARM32_FIX_OBJ_CORE:
                h32_addfix(agg, o, HF_ABS_WORD, H_CODE,
                           code_base + g_cf.cores[target].jit_offset, 0, NULL);
                break;
            case CF_ARM32_FIX_OBJ_EXTERN:
                h32_addfix_ext(agg, o, HF_ABS_MOVW, target, &g_cf.externs[target]);
                break;
            case CF_ARM32_FIX_OBJ_TLS:
                h32_addfix(agg, o, HF_ABS_WORD, H_TLS, target, 0, NULL);
                break;
            default: break;
            }
        }
    } else if (arch == ARCH_RV32) {
        for (uint32_t i = 0; i < cf_rv32_fixup_count(); i++) {
            uint32_t off, kind, target;
            cf_rv32_fixup_get(i, &off, &kind, &target);
            uint32_t o = code_base + off;
            switch (kind) {
            case CF_RV32_FIX_BRANCH:
            case CF_RV32_FIX_JMP:
            case CF_RV32_FIX_LABEL_ADDR:
            case CF_RV32_FIX_SWITCH_ENTRY:
                break;
            case CF_RV32_FIX_CORE_CALL:
                h32_addfix(agg, o, HF_CALL, H_CODE,
                           code_base + g_cf.cores[target].jit_offset, 0, NULL);
                break;
            case CF_RV32_FIX_EXTERN_CALL:
                h32_addfix_ext(agg, o, HF_CALL, target, &g_cf.externs[target]);
                break;
            case CF_RV32_FIX_OBJ_EXTERN:
                h32_addfix_ext(agg, o, HF_ABS_PAIR, target, &g_cf.externs[target]);
                break;
            case CF_RV32_FIX_STR:
                h32_addfix(agg, o, HF_ABS_PAIR, H_STR, str_base + target, 0, NULL);
                break;
            case CF_RV32_FIX_GLOB:
                h32_addfix(agg, o, HF_ABS_PAIR, H_DATA, data_base + target, 0, NULL);
                break;
            case CF_RV32_FIX_CORE_ADDR:
                h32_addfix(agg, o, HF_ABS_PAIR, H_CODE,
                           code_base + g_cf.cores[target].jit_offset, 0, NULL);
                break;
            case CF_RV32_FIX_OBJ_TLS:
                h32_addfix(agg, o, HF_ABS_PAIR, H_TLS, target, 0, NULL);
                break;
            default: break;
            }
        }
    } else if (arch == ARCH_PPC32) {
        for (uint32_t i = 0; i < cf_ppc32_fixup_count(); i++) {
            uint32_t off, kind, target;
            cf_ppc32_fixup_get(i, &off, &kind, &target);
            uint32_t o = code_base + off;
            switch (kind) {
            case CF_PPC32_FIX_BRANCH:
            case CF_PPC32_FIX_JMP:
                break;
            case CF_PPC32_FIX_CORE_CALL:
                h32_addfix(agg, o, HF_CALL, H_CODE,
                           code_base + g_cf.cores[target].jit_offset, 0, NULL);
                break;
            case CF_PPC32_FIX_EXTERN_CALL:
                h32_addfix_ext(agg, o, HF_CALL, target, &g_cf.externs[target]);
                break;
            case CF_PPC32_FIX_OBJ_EXTERN:
                h32_addfix_ext(agg, o, HF_ABS_PAIR, target, &g_cf.externs[target]);
                break;
            case CF_PPC32_FIX_STR:
                h32_addfix(agg, o, HF_ABS_PAIR, H_STR, str_base + target, 0, NULL);
                break;
            case CF_PPC32_FIX_GLOB:
                h32_addfix(agg, o, HF_ABS_PAIR, H_DATA, data_base + target, 0, NULL);
                break;
            case CF_PPC32_FIX_CORE_ADDR:
                h32_addfix(agg, o, HF_ABS_PAIR, H_CODE,
                           code_base + g_cf.cores[target].jit_offset, 0, NULL);
                break;
            case CF_PPC32_FIX_LABEL_ADDR:
                h32_addfix(agg, o, HF_ABS_PAIR, H_CODE,
                           code_base + cf_ppc32_label_offset(target), 0, NULL);
                break;
            case CF_PPC32_FIX_TEXT_ADDR:
                h32_addfix(agg, o, HF_ABS_PAIR, H_CODE, code_base + target, 0, NULL);
                break;
            case CF_PPC32_FIX_SWITCH_ENTRY:
                h32_addfix(agg, o, HF_ABS_WORD, H_CODE,
                           code_base + cf_ppc32_label_offset(target), 0, NULL);
                break;
            default: break;
            }
        }
    } else if (arch == ARCH_MIPS32) {
        for (uint32_t i = 0; i < cf_mips32_fixup_count(); i++) {
            uint32_t off, kind, target;
            cf_mips32_fixup_get(i, &off, &kind, &target);
            uint32_t o = code_base + off;
            switch (kind) {
            case CF_MIPS32_FIX_BRANCH:
            case CF_MIPS32_FIX_JMP:
                break;
            case CF_MIPS32_FIX_CORE_CALL:
                h32_addfix(agg, o, HF_CALL, H_CODE,
                           code_base + g_cf.cores[target].jit_offset, 0, NULL);
                break;
            case CF_MIPS32_FIX_EXTERN_CALL:
                h32_addfix_ext(agg, o, HF_CALL, target, &g_cf.externs[target]);
                break;
            case CF_MIPS32_FIX_OBJ_EXTERN:
                h32_addfix_ext(agg, o, HF_ABS_PAIR, target, &g_cf.externs[target]);
                break;
            case CF_MIPS32_FIX_STR:
                h32_addfix(agg, o, HF_ABS_PAIR, H_STR, str_base + target, 0, NULL);
                break;
            case CF_MIPS32_FIX_GLOB:
                h32_addfix(agg, o, HF_ABS_PAIR, H_DATA, data_base + target, 0, NULL);
                break;
            case CF_MIPS32_FIX_CORE_ADDR:
                h32_addfix(agg, o, HF_ABS_PAIR, H_CODE,
                           code_base + g_cf.cores[target].jit_offset, 0, NULL);
                break;
            case CF_MIPS32_FIX_LABEL_ADDR:
                h32_addfix(agg, o, HF_ABS_PAIR, H_CODE,
                           code_base + cf_mips32_label_offset(target), 0, NULL);
                break;
            case CF_MIPS32_FIX_TEXT_ADDR:
                h32_addfix(agg, o, HF_ABS_PAIR, H_CODE, code_base + target, 0, NULL);
                break;
            case CF_MIPS32_FIX_SWITCH_ENTRY:
                h32_addfix(agg, o, HF_ABS_WORD, H_CODE,
                           code_base + cf_mips32_label_offset(target), 0, NULL);
                break;
            default: break;
            }
        }
    } else if (arch == ARCH_OR1K) {
        for (uint32_t i = 0; i < cf_or1k_fixup_count(); i++) {
            uint32_t off, kind, target;
            cf_or1k_fixup_get(i, &off, &kind, &target);
            uint32_t o = code_base + off;
            switch (kind) {
            case CF_OR1K_FIX_BRANCH:
            case CF_OR1K_FIX_JMP:
                break;
            case CF_OR1K_FIX_CORE_CALL:
                h32_addfix(agg, o, HF_CALL, H_CODE,
                           code_base + g_cf.cores[target].jit_offset, 0, NULL);
                break;
            case CF_OR1K_FIX_EXTERN_CALL:
                h32_addfix_ext(agg, o, HF_CALL, target, &g_cf.externs[target]);
                break;
            case CF_OR1K_FIX_OBJ_EXTERN:
                h32_addfix_ext(agg, o, HF_ABS_PAIR, target, &g_cf.externs[target]);
                break;
            case CF_OR1K_FIX_STR:
                h32_addfix(agg, o, HF_ABS_PAIR, H_STR, str_base + target, 0, NULL);
                break;
            case CF_OR1K_FIX_GLOB:
                h32_addfix(agg, o, HF_ABS_PAIR, H_DATA, data_base + target, 0, NULL);
                break;
            case CF_OR1K_FIX_CORE_ADDR:
                h32_addfix(agg, o, HF_ABS_PAIR, H_CODE,
                           code_base + g_cf.cores[target].jit_offset, 0, NULL);
                break;
            case CF_OR1K_FIX_LABEL_ADDR:
                h32_addfix(agg, o, HF_ABS_PAIR, H_CODE,
                           code_base + cf_or1k_label_offset(target), 0, NULL);
                break;
            case CF_OR1K_FIX_TEXT_ADDR:
                h32_addfix(agg, o, HF_ABS_PAIR, H_CODE, code_base + target, 0, NULL);
                break;
            case CF_OR1K_FIX_SWITCH_ENTRY:
                h32_addfix(agg, o, HF_ABS_WORD, H_CODE,
                           code_base + cf_or1k_label_offset(target), 0, NULL);
                break;
            default: break;
            }
        }
    } else {
        free(xd.buf); free(xd.ptrs); return 1;
    }

    for (uint32_t i = 0; i < xd.nptr; i++) {
        H32Ptr rec = xd.ptrs[i];
        rec.off += data_base;
        switch (rec.init_kind) {
        case INIT_CORE:
            rec.space = H_CODE;
            rec.target = code_base + g_cf.cores[rec.target].jit_offset;
            break;
        case INIT_GLOBAL: {
            uint32_t id = cf_global_definition(rec.target);
            rec.space = H_DATA;
            rec.target = data_base + g_cf.globals[id].data_off;
            break;
        }
        case INIT_LABEL: {
            uint32_t lo = 0;
            if (arch == ARCH_ARM32) lo = cf_arm32_label_offset(rec.target);
            else if (arch == ARCH_RV32) lo = cf_rv32_label_offset(rec.target);
            else if (arch == ARCH_PPC32) lo = cf_ppc32_label_offset(rec.target);
            else if (arch == ARCH_MIPS32) lo = cf_mips32_label_offset(rec.target);
            else if (arch == ARCH_OR1K) lo = cf_or1k_label_offset(rec.target);
            rec.space = H_CODE;
            rec.target = code_base + lo;
            break;
        }
        case INIT_STRING:
            rec.space = H_STR;
            rec.target = str_base + (uint32_t)rec.addend;
            rec.addend = 0;
            break;
        case INIT_EXTERN: {
            const ExternFn *ef = &g_cf.externs[rec.target];
            rec.space = H_EXT;
            rec.name = h32strdup(h32_extern_name(ef));
            rec.is_var = ef->is_var ? 1 : 0;
            break;
        }
        default: break;
        }
        agg->ptr = h32grow(agg->ptr, &agg->ptr_cap, agg->nptr + 1, sizeof(*agg->ptr));
        agg->ptr[agg->nptr++] = rec;
    }
    uint32_t tls_size = xd.tls_size;
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        const GlobalVar *var = &g_cf.globals[i];
        if (!var->replacement && var->thread_local && var->data_off + var->byte_size > tls_size)
            tls_size = var->data_off + var->byte_size;
    }
    uint32_t tls_base = h32align(agg->tls_size, 16);
    if (tls_size) {
        uint32_t cap = tls_base + tls_size;
        uint8_t *t = realloc(agg->tls, cap);
        if (!t) cf_die(0, "cannot allocate ELF32 TLS template");
        agg->tls = t;
        memset(agg->tls + agg->tls_size, 0, cap - agg->tls_size);
        if (xd.tls && xd.tls_size)
            memcpy(agg->tls + tls_base, xd.tls, xd.tls_size < tls_size ? xd.tls_size : tls_size);
        agg->tls_size = cap;
    }
    free(xd.tls);
    free(xd.buf); free(xd.ptrs);

    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (!core->is_defined || !cf_core_has_body(core)) continue;
        H32Sym s; memset(&s, 0, sizeof(s));
        if (core->is_static) { char local[48]; snprintf(local, sizeof(local), "cf.local.fn.%u", i); s.name = h32strdup(local); }
        else s.name = h32strdup(core->name);
        s.is_code = 1; s.is_static = core->is_static ? 1 : 0;
        s.is_export = (!core->is_static && !strstr(s.name, "__cf_")) ? 1 : 0;
        s.offset = code_base + core->jit_offset;
        agg->sym = h32grow(agg->sym, &agg->sym_cap, agg->nsym + 1, sizeof(*agg->sym));
        agg->sym[agg->nsym++] = s;
        if ((int)g_cf.main_core_id == (int)i) { agg->main_off = s.offset; agg->has_main = true; }
        if ((int)g_cf.init_core_id == (int)i) {
            agg->inits = h32grow(agg->inits, &agg->init_cap, agg->ninits + 1, sizeof(*agg->inits));
            agg->inits[agg->ninits++] = s.offset;
        }
    }
    /* Preserve this unit's TLS symbol identity even when another unit
     * uses the same local name or global index. */
    uint32_t *global_sym = calloc(g_cf.global_count ? g_cf.global_count : 1, sizeof(*global_sym));
    if (!global_sym) cf_die(0, "cannot allocate ELF32 symbol map");
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        const GlobalVar *var = &g_cf.globals[i];
        if (var->replacement) continue;
        global_sym[i] = agg->nsym;
        H32Sym s; memset(&s, 0, sizeof(s));
        if (var->is_static) { char local[48]; snprintf(local, sizeof(local), "cf.local.data.%u", i); s.name = h32strdup(local); }
        else s.name = h32strdup(var->name);
        s.is_static = var->is_static ? 1 : 0;
        s.is_export = (!var->is_static && !strstr(s.name, "__cf_")) ? 1 : 0;
        s.is_tls = var->thread_local ? 1 : 0;
        s.tls_protected = s.is_tls && var->visibility == VIS_PROTECTED;
        if (s.is_tls && (var->visibility == VIS_HIDDEN || var->visibility == VIS_INTERNAL))
            s.is_export = 0;
        s.offset = var->thread_local ? tls_base + var->data_off : data_base + var->data_off;
        agg->sym = h32grow(agg->sym, &agg->sym_cap, agg->nsym + 1, sizeof(*agg->sym));
        agg->sym[agg->nsym++] = s;
    }
    for (uint32_t i = first_fix; i < agg->nfix; i++)
        if (agg->fix[i].space == H_TLS)
            agg->fix[i].target = global_sym[cf_global_definition(agg->fix[i].target)];
    free(global_sym);
    return 0;
}

static int h32_lookup(const H32Agg *agg, const char *name) {
    for (uint32_t i = 0; i < agg->nsym; i++)
        if (!agg->sym[i].is_static && !strcmp(agg->sym[i].name, name)) return (int)i;
    return -1;
}
static void h32_free(H32Agg *agg) {
    free(agg->code); free(agg->data); free(agg->tls); free(agg->str);
    for (uint32_t i = 0; i < agg->nfix; i++) free(agg->fix[i].name);
    for (uint32_t i = 0; i < agg->nptr; i++) free(agg->ptr[i].name);
    for (uint32_t i = 0; i < agg->nsym; i++) free(agg->sym[i].name);
    free(agg->fix); free(agg->ptr); free(agg->sym); free(agg->inits);
    memset(agg, 0, sizeof(*agg));
}

typedef struct { char name[CF_IDENT_SIZE]; uint32_t thunk_off, got_off; } H32Import;

/* Arch-specific instruction patchers. */
static void h32_patch_call(int arch, uint8_t *text, uint32_t off, uint32_t target_va,
                           uint32_t text_va) {
    uint8_t *p = text + off;
    if (arch == ARCH_ARM32) {
        int64_t delta = (int64_t)target_va - (int64_t)(text_va + off + 8u);
        uint32_t w = h32get32(p);
        w = (w & 0xff000000u) | ((uint32_t)(delta >> 2) & 0x00ffffffu);
        h32put32(p, w);
    } else if (arch == ARCH_RV32) {
        int64_t delta = (int64_t)target_va - (int64_t)(text_va + off);
        uint32_t old = h32get32(p);
        uint32_t rd = (old >> 7) & 31u;
        uint32_t u = (uint32_t)delta;
        uint32_t w = (((u >> 20) & 1u) << 31) | (((u >> 1) & 0x3ffu) << 21) |
                     (((u >> 11) & 1u) << 20) | (((u >> 12) & 0xffu) << 12) |
                     (rd << 7) | 0x6fu;
        h32put32(p, w);
    } else if (arch == ARCH_PPC32) {
        int32_t delta = (int32_t)target_va - (int32_t)(text_va + off);
        uint32_t w = (18u << 26) | ((uint32_t)delta & 0x03fffffcu) | 1u;
        h32put32be(p, w);
    } else if (arch == ARCH_MIPS32) {
        uint32_t w = (3u << 26) | ((target_va >> 2) & 0x03ffffffu);
        h32put32be(p, w);
    } else if (arch == ARCH_OR1K) {
        int32_t delta = (int32_t)target_va - (int32_t)(text_va + off);
        uint32_t old = h32get32be(p);
        uint32_t w = (old & 0xfc000000u) | (((uint32_t)delta >> 2) & 0x03ffffffu);
        h32put32be(p, w);
    }
}

static void h32_patch_abs(int arch, uint8_t *text, uint32_t off, uint32_t val, uint8_t kind) {
    uint8_t *p = text + off;
    if (kind == HF_ABS_MOVW) {
        uint32_t w0 = h32get32(p);
        w0 = (w0 & ~0x000f0fffu) | ((val & 0xf000u) << 4) | (val & 0x0fffu);
        h32put32(p, w0);
        uint32_t w1 = h32get32(p + 4);
        uint32_t hi = val >> 16;
        w1 = (w1 & ~0x000f0fffu) | ((hi & 0xf000u) << 4) | (hi & 0x0fffu);
        h32put32(p + 4, w1);
        return;
    }
    if (kind == HF_ABS_WORD) {
        if (h32_big_endian()) h32put32be(p, val);
        else h32put32(p, val);
        return;
    }
    /* HF_ABS_PAIR */
    if (arch == ARCH_RV32) {
        uint32_t hi = (val + 0x800u) >> 12;
        int32_t lo = (int32_t)(val - (hi << 12));
        uint32_t w0 = h32get32(p);
        uint32_t w1 = h32get32(p + 4);
        w0 = (w0 & 0x00000fffu) | ((hi & 0xfffffu) << 12);
        w1 = (w1 & 0x000fffffu) | (((uint32_t)lo & 0xfffu) << 20);
        h32put32(p, w0);
        h32put32(p + 4, w1);
    } else if (arch == ARCH_PPC32) {
        uint32_t w0 = h32get32be(p);
        uint32_t w1 = h32get32be(p + 4);
        uint32_t hi = (val + 0x8000u) >> 16;
        w0 = (w0 & 0xffff0000u) | (hi & 0xffffu);
        w1 = (w1 & 0xffff0000u) | (val & 0xffffu);
        h32put32be(p, w0);
        h32put32be(p + 4, w1);
    } else if (arch == ARCH_MIPS32) {
        uint32_t w0 = h32get32be(p);
        uint32_t w1 = h32get32be(p + 4);
        uint32_t hi = (val + 0x8000u) >> 16;
        w0 = (w0 & 0xffff0000u) | (hi & 0xffffu);
        w1 = (w1 & 0xffff0000u) | (val & 0xffffu);
        h32put32be(p, w0);
        h32put32be(p + 4, w1);
    } else if (arch == ARCH_OR1K) {
        uint32_t w0 = h32get32be(p);
        uint32_t w1 = h32get32be(p + 4);
        w0 = (w0 & 0xffff0000u) | ((val >> 16) & 0xffffu);
        w1 = (w1 & 0xffff0000u) | (val & 0xffffu);
        h32put32be(p, w0);
        h32put32be(p + 4, w1);
    }
}

static uint32_t h32_emit_entry(int arch, uint8_t *e, uint32_t cap, const H32Agg *agg,
                               uint32_t main_va, uint32_t start_thunk_va,
                               const uint32_t *init_vas, uint32_t ninits) {
    (void)agg;
    uint32_t off = 0;
    #define E32(w) do { h32put32(e + off, (uint32_t)(w)); off += 4; } while (0)
    #define E32BE(w) do { h32put32be(e + off, (uint32_t)(w)); off += 4; } while (0)
    if (arch == ARCH_ARM32) {
        Arm32Buf b = { .buf = e, .off = 0, .cap = cap };
        for (uint32_t i = 0; i < ninits; i++) {
            arm32_mov32(&b, ARM_R12, init_vas[i]);
            arm32_blx(&b, ARM_R12);
        }
        arm32_mov_reg(&b, ARM_R4, ARM_SP);
        arm32_ldr_imm(&b, ARM_R1, ARM_SP, 0);
        arm32_dp_imm(&b, ARM_CC_AL, ARM_OP_ADD, false, ARM_SP, ARM_R2, 4);
        arm32_mov_imm(&b, ARM_R3, 0);
        arm32_dp_imm(&b, ARM_CC_AL, ARM_OP_SUB, false, ARM_SP, ARM_SP, 16);
        arm32_str_imm(&b, ARM_R3, ARM_SP, 0);
        arm32_str_imm(&b, ARM_R3, ARM_SP, 4);
        arm32_str_imm(&b, ARM_R4, ARM_SP, 8);
        arm32_mov32(&b, ARM_R0, main_va);
        arm32_mov32(&b, ARM_R12, start_thunk_va);
        arm32_blx(&b, ARM_R12);
        arm32_b(&b, 0);
        return b.off;
    } else if (arch == ARCH_RV32) {
        /* RISC-V helpers: registers sp=2, t0=5, t1=6, a0=10..a3=13. */
        #define RV_ADDI(rd,rs,imm) E32((((uint32_t)(imm)&0xfffu)<<20)|((rs)<<15)|((rd)<<7)|0x13u)
        #define RV_LW(rd,rs,imm) E32((((uint32_t)(imm)&0xfffu)<<20)|((rs)<<15)|(2u<<12)|((rd)<<7)|0x03u)
        #define RV_SW(rs2,rs1,imm) E32(((((uint32_t)(imm)>>5)&0x7fu)<<25)|((rs2)<<20)|((rs1)<<15)|(2u<<12)|(((uint32_t)(imm)&0x1fu)<<7)|0x23u)
        #define RV_LUI(rd,imm20) E32((((uint32_t)(imm20)&0xfffffu)<<12)|((rd)<<7)|0x37u)
        #define RV_JALR(rd,rs,imm) E32((((uint32_t)(imm)&0xfffu)<<20)|((rs)<<15)|((rd)<<7)|0x67u)
        #define RV_LI(rd,val) do { uint32_t _v=(uint32_t)(val); uint32_t _hi=(_v+0x800u)>>12; int32_t _lo=(int32_t)(_v-(_hi<<12)); if ((uint32_t)_hi) RV_LUI(rd,_hi); else RV_ADDI(rd,0,0); if (_lo) RV_ADDI(rd,rd,_lo); } while (0)
        for (uint32_t i = 0; i < ninits; i++) { RV_LI(6, init_vas[i]); RV_JALR(1, 6, 0); }
        RV_LW(11, 2, 0);      /* a1 = argc */
        RV_ADDI(12, 2, 4);    /* a2 = argv */
        RV_ADDI(5, 2, 0);     /* t0 = stack_end */
        RV_ADDI(2, 2, -16);
        RV_SW(0, 2, 0); RV_SW(0, 2, 4); RV_SW(5, 2, 8);
        RV_LI(10, main_va);   /* a0 = main */
        RV_ADDI(13, 0, 0);    /* a3 = init = 0 */
        RV_LI(6, start_thunk_va);
        RV_JALR(1, 6, 0);
        E32(0x0000006fu); /* j . */
        #undef RV_ADDI
        #undef RV_LW
        #undef RV_SW
        #undef RV_LUI
        #undef RV_JALR
        #undef RV_LI
        return off;
    } else if (arch == ARCH_PPC32) {
        #define PPC_LI(rd,val) do { uint32_t _v=(uint32_t)(val); E32BE((15u<<26)|((rd)<<21)|((_v>>16)&0xffffu)); E32BE((24u<<26)|((rd)<<21)|((rd)<<16)|(_v&0xffffu)); } while (0)
        for (uint32_t i = 0; i < ninits; i++) { PPC_LI(12, init_vas[i]); E32BE((31u<<26)|(12u<<21)|(467u<<1)); E32BE((19u<<26)|(20u<<21)|(528u<<1)|1u); }
        E32BE((32u<<26)|(4u<<21)|(1u<<16));          /* lwz r4,0(r1) argc */
        E32BE((14u<<26)|(5u<<21)|(1u<<16)|4u);       /* addi r5,r1,4 argv */
        PPC_LI(3, main_va);
        E32BE((14u<<26)|(6u<<21)|6u);                /* li r6,0 */
        E32BE((14u<<26)|(7u<<21)|7u);
        E32BE((14u<<26)|(8u<<21)|8u);
        E32BE((31u<<26)|(1u<<21)|(9u<<16)|(1u<<11)|(444u<<1)); /* mr r9,r1 */
        PPC_LI(12, start_thunk_va);
        E32BE((31u<<26)|(12u<<21)|(467u<<1));        /* mtctr r12 */
        E32BE((19u<<26)|(20u<<21)|(528u<<1)|1u);     /* bctrl */
        E32BE((18u<<26));                            /* b . */
        #undef PPC_LI
        return off;
    } else if (arch == ARCH_MIPS32) {
        #define M_LI(rt,val) do { uint32_t _v=(uint32_t)(val); E32BE((0x0fu<<26)|((rt)<<16)|((_v>>16)&0xffffu)); E32BE((0x0du<<26)|((rt)<<21)|((rt)<<16)|(_v&0xffffu)); } while (0)
        for (uint32_t i = 0; i < ninits; i++) { M_LI(25, init_vas[i]); E32BE((25u<<21)|(31u<<11)|0x09u); E32BE(0); }
        E32BE((0x23u<<26)|(29u<<21)|(8u<<16));       /* lw t0,0(sp) */
        E32BE((0x09u<<26)|(29u<<21)|(9u<<16)|4u);    /* addiu t1,sp,4 */
        E32BE((0x09u<<26)|(29u<<21)|(29u<<16)|(uint16_t)-32); /* addiu sp,sp,-32 */
        E32BE((0x2bu<<26)|(29u<<21)|(0u<<16)|16u);   /* sw zero,16(sp) */
        E32BE((0x2bu<<26)|(29u<<21)|(0u<<16)|20u);
        E32BE((0x2bu<<26)|(29u<<21)|(8u<<16)|24u);
        M_LI(4, main_va);                            /* a0 */
        E32BE((0u<<21)|(8u<<16)|(5u<<11)|0x21u);     /* addu a1,t0,zero */
        E32BE((0u<<21)|(9u<<16)|(6u<<11)|0x21u);     /* addu a2,t1,zero */
        E32BE((0u<<21)|(0u<<16)|(7u<<11)|0x21u);     /* addu a3,zero,zero */
        M_LI(25, start_thunk_va);
        E32BE((25u<<21)|(31u<<11)|0x09u);            /* jalr t9 */
        E32BE(0);                                    /* nop */
        E32BE((0x04u<<26)|(uint16_t)-1);             /* b . */
        E32BE(0);
        #undef M_LI
        return off;
    } else if (arch == ARCH_OR1K) {
        #define O_LI(rd,val) do { uint32_t _v=(uint32_t)(val); E32BE((0x06u<<26)|((rd)<<21)|((_v>>16)&0xffffu)); E32BE((0x2au<<26)|((rd)<<21)|((rd)<<16)|(_v&0xffffu)); } while (0)
        for (uint32_t i = 0; i < ninits; i++) {
            O_LI(13, init_vas[i]);
            E32BE(0x48000000u | (13u << 11)); /* l.jalr r13 */
            E32BE(0x15000000u);              /* nop */
        }
        E32BE((0x21u<<26)|(4u<<21)|(1u<<16));        /* l.lwz r4,0(r1) */
        E32BE((0x27u<<26)|(5u<<21)|(1u<<16)|4u);     /* l.addi r5,r1,4 */
        O_LI(3, main_va);
        E32BE((0x27u<<26)|(6u<<21)|6u);              /* li r6,0 */
        E32BE((0x27u<<26)|(7u<<21)|7u);
        E32BE((0x27u<<26)|(8u<<21)|8u);
        E32BE((0x38u<<26)|(10u<<21)|(1u<<16));       /* l.add r10,r1,r0 */
        E32BE((0x27u<<26)|(1u<<21)|(1u<<16)|(uint16_t)-8); /* addi sp,sp,-8 */
        E32BE((0x35u<<26)|(10u<<16)|(1u<<11));       /* sw r10,0(r1) */
        O_LI(13, start_thunk_va);
        E32BE(0x48000000u | (13u << 11));            /* l.jalr r13 */
        E32BE(0x15000000u);                          /* nop */
        E32BE(0x00000000u);                          /* l.j . */
        E32BE(0x15000000u);
        #undef O_LI
        return off;
    }
    #undef E32
    #undef E32BE
    return off;
}


static uint32_t h32_base(void) {
    switch (g_cf.target_arch) {
    case ARCH_ARM32: return 0x00010000u;
    case ARCH_RV32: return 0x00010000u;
    case ARCH_PPC32: return 0x10000000u;
    case ARCH_MIPS32: return 0x00400000u;
    case ARCH_OR1K: return 0x00010000u;
    default: return 0x00010000u;
    }
}
static uint16_t h32_e_machine(void) {
    switch (g_cf.target_arch) {
    case ARCH_ARM32: return 40;   /* EM_ARM */
    case ARCH_RV32: return 243;   /* EM_RISCV */
    case ARCH_PPC32: return 20;   /* EM_PPC */
    case ARCH_MIPS32: return 8;   /* EM_MIPS */
    case ARCH_OR1K: return 92;    /* EM_OPENRISC */
    default: return 0;
    }
}
static uint32_t h32_e_flags(void) {
    switch (g_cf.target_arch) {
    case ARCH_ARM32: return 0x05000400u; /* EABI5 | hard-float */
    case ARCH_RV32: return 0x00000004u | ((g_cf.cli_flags & CLI_DENSITY) ? 1u : 0u);
    case ARCH_MIPS32: return 0x70000000u; /* ARCH_32R2 */
    default: return 0;
    }
}
static uint32_t h32_glob_dat_type(void) {
    switch (g_cf.target_arch) {
    case ARCH_ARM32: return 21;  /* R_ARM_GLOB_DAT */
    case ARCH_RV32: return 1;    /* R_RISCV_32 */
    case ARCH_PPC32: return 20;  /* R_PPC_GLOB_DAT */
    case ARCH_MIPS32: return 51; /* R_MIPS_GLOB_DAT */
    case ARCH_OR1K: return 15;   /* R_OR1K_GLOB_DAT */
    default: return 6;
    }
}
static uint32_t h32_thunk_size(void) {
    switch (g_cf.target_arch) {
    case ARCH_ARM32: return 12;
    case ARCH_RV32: return 16;
    default: return 20;
    }
}

typedef struct { char name[CF_IDENT_SIZE]; uint32_t is_code, offset, sym; } H32Export;
static int h32_export_cmp(const void *a, const void *b) {
    return strcmp(((const H32Export *)a)->name, ((const H32Export *)b)->name);
}

static bool h32_use_rela(void) {
    return g_cf.target_arch == ARCH_RV32 || g_cf.target_arch == ARCH_PPC32;
}
static uint32_t h32_rel_size(void) { return h32_use_rela() ? 12u : 8u; }
static void h32_put_rel(uint8_t *p, uint32_t off, uint32_t sym, uint32_t type,
                        uint32_t addend, bool rela) {
    h32e32(p, off);
    h32e32(p + 4, (sym << 8) | (type & 0xffu));
    if (rela) h32e32(p + 8, addend);
}
static uint32_t h32_local_sym(uint8_t *file, uint32_t dynsym_off, uint32_t idx, uint32_t value) {
    uint8_t *s = file + dynsym_off + idx * 16u;
    memset(s, 0, 16);
    h32e32(s + 4, value);
    s[12] = 0;      /* LOCAL NOTYPE */
    h32e16(s + 14, 1);
    return idx;
}

static uint32_t h32_text_relocs_for(uint32_t kind) {
    if (g_cf.target_arch == ARCH_RV32) return kind == HF_ABS_PAIR ? 0u : 1u;
    if (g_cf.target_arch == ARCH_ARM32) return kind == HF_ABS_MOVW ? 2u : 1u;
    return kind == HF_ABS_PAIR ? 2u : 1u;
}

uint32_t cf_elf32_tls_resolver(void) {
    const char *name = g_cf.target_arch == ARCH_X86 ? "___tls_get_addr" : "__tls_get_addr";
    for (uint32_t i = 0; i < g_cf.extern_count; i++)
        if (!strcmp(g_cf.externs[i].name, name)) return i;
    if (g_cf.extern_count >= MAX_EXTERNS) cf_die(0, "extern table overflow");
    uint32_t id = g_cf.extern_count++;
    memset(&g_cf.externs[id], 0, sizeof(g_cf.externs[id]));
    snprintf(g_cf.externs[id].name, sizeof(g_cf.externs[id].name), "%s", name);
    return id;
}

static int h32_write_exec(H32Agg *agg, const char *path, bool shared, const char *soname) {
    if (!shared && !agg->has_main) { fprintf(stderr, "cfabric: --exe requires main()\n"); return 1; }
    int arch = g_cf.target_arch;
    uint32_t tls_words = 0, ntls_syms = 0;
    for (uint32_t i = 0; i < agg->nsym; i++) {
        agg->sym[i].tls_slot = UINT32_MAX;
        if (agg->sym[i].is_tls) ntls_syms++;
    }
    /* Each referenced symbol gets one TP offset in executables or a
     * {module, offset} tls_index in shared libraries. */
    for (uint32_t i = 0; i < agg->nfix; i++) {
        H32Fix *f = &agg->fix[i];
        if (f->space != H_TLS) continue;
        H32Sym *s = &agg->sym[f->target];
        if (s->tls_slot != UINT32_MAX) continue;
        s->tls_slot = tls_words;
        tls_words += shared ? 2u : 1u;
    }
    bool has_tls = agg->tls_size != 0 || ntls_syms != 0;
    if (has_tls && arch != ARCH_ARM32 && arch != ARCH_RV32) {
        fprintf(stderr, "cfabric: hosted ELF32 TLS is only implemented for ARMv7 and RV32\n");
        return 1;
    }
    H32Import *im = calloc(512, sizeof(*im));
    uint32_t nimp = 0;
    if (!im) cf_die(0, "out of memory");
    int start_idx = -1;
    #define H32_IMP(name_) ({ \
        const char *_nm = (name_); int _id = -1; \
        for (uint32_t _i = 0; _i < nimp; _i++) \
            if (!strcmp(im[_i].name, _nm)) { _id = (int)_i; break; } \
        if (_id < 0) { \
            if (nimp >= 512) cf_die(0, "too many ELF32 imports"); \
            _id = (int)nimp++; snprintf(im[_id].name, sizeof(im[_id].name), "%s", _nm); \
        } \
        _id; })
    if (!shared) start_idx = H32_IMP(cf_elf_direct_entry() ? "exit" : "__libc_start_main");
    for (uint32_t i = 0; i < agg->nfix; i++) {
        H32Fix *f = &agg->fix[i];
        if (f->space != H_EXT) continue;
        int sid = h32_lookup(agg, f->name);
        if (sid >= 0) {
            f->space = agg->sym[sid].is_code ? H_CODE : H_DATA;
            f->target = agg->sym[sid].offset;
        } else if (f->kind == HF_CALL) {
            if (f->is_var) { fprintf(stderr, "cfabric: imported data symbol '%s' not supported\n", f->name); free(im); return 1; }
            f->target = (uint32_t)H32_IMP(f->name);
        } else {
            f->target = (uint32_t)H32_IMP(f->name);
        }
    }
    for (uint32_t i = 0; i < agg->nptr; i++) {
        H32Ptr *p = &agg->ptr[i];
        if (p->space != H_EXT) continue;
        int sid = h32_lookup(agg, p->name);
        if (sid >= 0) {
            p->space = agg->sym[sid].is_code ? H_CODE : H_DATA;
            p->target = agg->sym[sid].offset;
        } else if (!p->is_var) {
            p->target = (uint32_t)H32_IMP(p->name);
        } else {
            fprintf(stderr, "cfabric: imported data pointer '%s' is not supported in ELF32\n", p->name);
            free(im); return 1;
        }
    }
    #undef H32_IMP

    H32Export *exports = NULL;
    uint32_t nexports = 0;
    {
        exports = calloc((agg->nsym ? agg->nsym : 1) + 1, sizeof(*exports));
        if (!exports) cf_die(0, "out of memory");
        for (uint32_t i = 0; i < agg->nsym; i++) {
            if (!agg->sym[i].is_export || agg->sym[i].is_static) continue;
            if (!shared && agg->sym[i].is_tls) continue; /* keep IE TLS definitions local */
            const char *nm = agg->sym[i].name;
            if (!strncmp(nm, "cf.", 3) || !strncmp(nm, ".L", 2)) continue;
            bool dup = false;
            for (uint32_t j = 0; j < nexports; j++) if (!strcmp(exports[j].name, nm)) dup = true;
            if (dup) continue;
            snprintf(exports[nexports].name, sizeof(exports[nexports].name), "%s", nm);
            exports[nexports].is_code = agg->sym[i].is_code;
            exports[nexports].offset = agg->sym[i].offset;
            exports[nexports].sym = i;
            if (agg->sym[i].is_tls) ntls_syms--; /* already in exports */
            nexports++;
        }
        qsort(exports, nexports, sizeof(*exports), h32_export_cmp);
    }

    const char *interp = cf_elf_interp_path();
    const char *libc = cf_elf_libc_soname();
    const char *soname_s = soname && *soname ? soname : "libcfabric.so";
    uint32_t interp_size = shared ? 0 : (uint32_t)strlen(interp) + 1;
    uint32_t phnum = (shared ? 4u : 5u) + (has_tls ? 1u : 0u);
    uint32_t hdr_size = 52u + phnum * 32u;
    uint32_t interp_off = hdr_size;
    uint32_t text_off = shared ? h32align(hdr_size, 16) : h32align(interp_off + interp_size, 16);
    uint32_t base = shared ? 0u : h32_base();
    uint64_t text_va = (uint64_t)base + text_off;
    uint32_t code_size = h32align(agg->code_len, 16);
    uint32_t thunk_off = code_size;
    uint32_t tsize = h32_thunk_size();
    uint32_t thunk_total = nimp * tsize;
    uint32_t entry_off = h32align(thunk_off + thunk_total, 16);
    uint32_t entry_size = shared ? 0u : 256u;
    uint32_t text_size = h32align(entry_off + entry_size, 16);
    uint64_t entry_va = text_va + entry_off;
    uint32_t const_off = h32align(text_off + text_size, 16);
    uint64_t const_va = (uint64_t)base + const_off;
    uint32_t const_size = agg->str_len;

    uint32_t nloc = 0, nrel = 0;
    if (shared) {
        bool rv = arch == ARCH_RV32;
        nrel = nimp; /* GLOB_DAT */
        for (uint32_t i = 0; i < agg->nfix; i++) {
            uint8_t k = agg->fix[i].kind;
            if (k == HF_CALL) continue;
            if (rv && k == HF_ABS_PAIR) continue;
            nloc += 1u;
            nrel += h32_text_relocs_for(k);
        }
        nloc += agg->nptr;
        nrel += agg->nptr;
        if (!rv) {
            nloc += nimp;
            nrel += nimp * (arch == ARCH_ARM32 ? 1u : 2u);
        }
    } else {
        nrel = nimp;
    }
    nrel += tls_words;
    uint32_t nrel_ent = shared ? h32_rel_size() : 12u;

    bool add_libm = false;
    for (uint32_t i = 0; i < nimp; i++)
        if (cf_elf_symbol_needs_libm(im[i].name)) { add_libm = true; break; }
    const char *libm_name = add_libm ? cf_elf_libm_soname() : NULL;
    add_libm = libm_name != NULL;
    size_t dcap = 80 + (size_t)(nimp + nexports + 1) * (CF_IDENT_SIZE + 8);
    uint8_t *dynstr = calloc(1, dcap);
    uint32_t *name_off = calloc(nimp ? nimp : 1, sizeof(*name_off));
    uint32_t *exp_name_off = calloc(nexports ? nexports : 1, sizeof(*exp_name_off));
    if (!dynstr || !name_off || !exp_name_off) cf_die(0, "out of memory");
    uint32_t dlen = 1;
    uint32_t needed_off = dlen;
    size_t ln = strlen(libc) + 1;
    memcpy(dynstr + dlen, libc, ln); dlen += (uint32_t)ln;
    uint32_t libm_needed_off = 0;
    if (add_libm) {
        libm_needed_off = dlen;
        size_t lmlen = strlen(libm_name) + 1;
        memcpy(dynstr + dlen, libm_name, lmlen); dlen += (uint32_t)lmlen;
    }
    uint32_t soname_off = 0;
    if (shared) {
        soname_off = dlen;
        size_t sn = strlen(soname_s) + 1;
        memcpy(dynstr + dlen, soname_s, sn); dlen += (uint32_t)sn;
    }
    for (uint32_t i = 0; i < nimp; i++) {
        name_off[i] = dlen;
        size_t n = strlen(im[i].name) + 1;
        memcpy(dynstr + dlen, im[i].name, n); dlen += (uint32_t)n;
    }
    for (uint32_t i = 0; i < nexports; i++) {
        exp_name_off[i] = dlen;
        size_t n = strlen(exports[i].name) + 1;
        memcpy(dynstr + dlen, exports[i].name, n); dlen += (uint32_t)n;
    }
    uint32_t dynstr_off = h32align(const_off + const_size, 4);
    uint32_t dynsym_off = h32align(dynstr_off + dlen, 4);
    uint32_t nsyms = 1 + nimp + nexports + ntls_syms + (shared ? nloc : 0);
    uint32_t dynsym_size = nsyms * 16u;
    uint32_t nbucket = (nimp + nexports) ? nimp + nexports : 1;
    uint32_t hash_off = h32align(dynsym_off + dynsym_size, 4);
    uint32_t hash_size = 8u + nbucket * 4u + nsyms * 4u;
    uint32_t rela_off = h32align(hash_off + hash_size, 4);
    uint32_t rela_size = nrel * nrel_ent;
    uint32_t rx_end = h32align(rela_off + rela_size, 16);
    uint32_t data_off = h32align(rx_end, 0x1000u);
    uint32_t got_off = h32align(agg->data_len, 4);
    uint32_t got_size = nimp * 4u;
    for (uint32_t i = 0; i < nimp; i++) {
        im[i].thunk_off = thunk_off + i * tsize;
        im[i].got_off = i * 4u;
    }
    uint32_t tls_got_off = h32align(got_off + got_size, 4);
    uint32_t tls_got_size = tls_words * 4u;
    uint32_t dynamic_rel = h32align(tls_got_off + tls_got_size, 4);
    uint32_t ndyn = (shared ? 12u : 10u) + (add_libm ? 1u : 0u);
    uint32_t dynamic_size = ndyn * 8u;
    uint32_t tls_file_rel = h32align(dynamic_rel + dynamic_size, has_tls ? 16u : 4u);
    uint32_t tls_file_off = data_off + tls_file_rel;
    uint32_t rw_file_size = tls_file_rel + agg->tls_size;
    uint32_t rw_memsz = h32align(rw_file_size, 0x1000u);
    uint64_t rw_va = (uint64_t)base + data_off;
    uint64_t got_va = rw_va + got_off;
    uint64_t tls_got_va = rw_va + tls_got_off;
    uint64_t tls_va = rw_va + tls_file_rel;
    uint64_t dynamic_va = rw_va + dynamic_rel;
    uint64_t dynstr_va = (uint64_t)base + dynstr_off;
    uint64_t dynsym_va = (uint64_t)base + dynsym_off;
    uint64_t hash_va = (uint64_t)base + hash_off;
    uint64_t rela_va = (uint64_t)base + rela_off;
    uint64_t file_size = (uint64_t)data_off + rw_file_size;

    uint8_t *file = calloc((size_t)file_size, 1);
    if (!file) cf_die(0, "out of memory");
    if (interp_size) memcpy(file + interp_off, interp, interp_size);
    if (agg->code_len) memcpy(file + text_off, agg->code, agg->code_len);
    if (const_size) memcpy(file + const_off, agg->str, const_size);
    if (agg->data_len) memcpy(file + data_off, agg->data, agg->data_len);
    if (agg->tls_size) memcpy(file + tls_file_off, agg->tls, agg->tls_size);
    memcpy(file + dynstr_off, dynstr, dlen);
    uint8_t *text = file + text_off;

    /* Import thunks. */
    for (uint32_t i = 0; i < nimp; i++) {
        uint8_t *t = text + im[i].thunk_off;
        uint64_t slot = got_va + im[i].got_off; /* base 0 in shared */
        if (arch == ARCH_ARM32) {
            h32put32(t, 0xE59FC000u);
            h32put32(t + 4, 0xE59CF000u);
            h32put32(t + 8, (uint32_t)slot);
        } else if (arch == ARCH_RV32) {
            uint32_t v;
            if (shared) {
                uint32_t thunk_va = (uint32_t)(text_va + im[i].thunk_off);
                int32_t delta = (int32_t)((uint32_t)slot - thunk_va);
                v = 0;
                uint32_t hi = ((uint32_t)delta + 0x800u) >> 12;
                uint32_t lo = (uint32_t)delta & 0xfffu;
                h32put32(t, ((hi & 0xfffffu) << 12) | (5u << 7) | 0x17u); /* auipc t0 */
                h32put32(t + 4, ((lo & 0xfffu) << 20) | (5u << 15) | (5u << 7) | 0x13u);
            } else {
                v = (uint32_t)slot;
                uint32_t hi = (v + 0x800u) >> 12;
                int32_t lo = (int32_t)(v - (hi << 12));
                h32put32(t, ((hi & 0xfffffu) << 12) | (5u << 7) | 0x37u);
                h32put32(t + 4, (((uint32_t)lo & 0xfffu) << 20) | (5u << 15) | (5u << 7) | 0x13u);
            }
            h32put32(t + 8, (5u << 15) | (2u << 12) | (5u << 7) | 0x03u);
            h32put32(t + 12, (5u << 15) | 0x67u);
        } else if (arch == ARCH_PPC32) {
            uint32_t v = (uint32_t)slot;
            h32put32be(t, (15u << 26) | (12u << 21));
            h32put32be(t + 4, (24u << 26) | (12u << 21) | (12u << 16));
            if (!shared || true) {
                h32put32be(t, (15u << 26) | (12u << 21) | ((v >> 16) & 0xffffu));
                h32put32be(t + 4, (24u << 26) | (12u << 21) | (12u << 16) | (v & 0xffffu));
            }
            h32put32be(t + 8, (32u << 26) | (12u << 21) | (12u << 16));
            h32put32be(t + 12, (31u << 26) | (12u << 21) | (467u << 1));
            h32put32be(t + 16, (19u << 26) | (20u << 21) | (528u << 1));
        } else if (arch == ARCH_MIPS32) {
            uint32_t v = (uint32_t)slot;
            h32put32be(t, (0x0fu << 26) | (25u << 16) | ((v >> 16) & 0xffffu));
            h32put32be(t + 4, (0x0du << 26) | (25u << 21) | (25u << 16) | (v & 0xffffu));
            h32put32be(t + 8, (0x23u << 26) | (25u << 21) | (25u << 16));
            h32put32be(t + 12, (25u << 21) | 0x08u);
            h32put32be(t + 16, 0);
        } else if (arch == ARCH_OR1K) {
            uint32_t v = (uint32_t)slot;
            h32put32be(t, (0x06u << 26) | (13u << 21) | ((v >> 16) & 0xffffu));
            h32put32be(t + 4, (0x2au << 26) | (13u << 21) | (13u << 16) | (v & 0xffffu));
            h32put32be(t + 8, (0x21u << 26) | (13u << 21) | (13u << 16));
            h32put32be(t + 12, 0x44000000u | (13u << 11));
            h32put32be(t + 16, 0x15000000u);
        }
    }
    /* Calls. */
    for (uint32_t i = 0; i < agg->nfix; i++) {
        H32Fix *f = &agg->fix[i];
        if (f->kind != HF_CALL) continue;
        if (f->space == H_CODE)
            h32_patch_call(arch, text, f->off, (uint32_t)(text_va + f->target), (uint32_t)text_va);
        else if (f->space == H_EXT)
            h32_patch_call(arch, text, f->off,
                           (uint32_t)(text_va + im[f->target].thunk_off), (uint32_t)text_va);
    }
    uint32_t tls_dyn_base = 1 + nimp + nexports;
    uint32_t *tls_dynidx = calloc(agg->nsym ? agg->nsym : 1, sizeof(*tls_dynidx));
    if (!tls_dynidx) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < nexports; i++)
        if (agg->sym[exports[i].sym].is_tls)
            tls_dynidx[exports[i].sym] = 1u + nimp + i;
    uint32_t tls_pos = 0;
    for (uint32_t i = 0; i < agg->nsym; i++)
        if (agg->sym[i].is_tls && !tls_dynidx[i]) tls_dynidx[i] = tls_dyn_base + tls_pos++;
    uint32_t local_next = tls_dyn_base + ntls_syms;
    uint32_t rel_next = 0;
    uint8_t *relbase = file + rela_off;
    #define ADD_REL(off_, sym_, type_, addend_) do { \
        h32_put_rel(relbase + (size_t)rel_next * nrel_ent, (off_), (sym_), (type_), \
                    (uint32_t)(addend_), h32_use_rela()); \
        rel_next++; \
    } while (0)
    if (shared) {
        for (uint32_t i = 0; i < nimp; i++)
            ADD_REL((uint32_t)(got_va + im[i].got_off), i + 1u, h32_glob_dat_type(), 0);
        for (uint32_t i = 0; i < agg->nsym; i++) {
            uint32_t slot = agg->sym[i].tls_slot;
            if (slot == UINT32_MAX) continue;
            uint32_t val = (uint32_t)(tls_got_va + slot * 4u);
            /* R_RISCV_TLS_DTPMOD32/DTPREL32 or R_ARM_TLS_DTPMOD32/DTPOFF32. */
            ADD_REL(val, tls_dynidx[i], arch == ARCH_RV32 ? 6u : 17u, 0);
            ADD_REL(val + 4u, tls_dynidx[i], arch == ARCH_RV32 ? 8u : 18u, 0);
        }
    }
    /* Absolute fixups. Use the same literal or instruction pair as an
     * ordinary address, but point it at the TLS GOT slot. */
    for (uint32_t i = 0; i < agg->nfix; i++) {
        H32Fix *f = &agg->fix[i];
        if (f->kind == HF_CALL) continue;
        uint32_t val;
        if (f->space == H_TLS) {
            val = (uint32_t)(tls_got_va + agg->sym[f->target].tls_slot * 4u);
        } else if (f->space == H_CODE) val = (uint32_t)(text_va + f->target);
        else if (f->space == H_DATA) val = (uint32_t)(rw_va + f->target);
        else if (f->space == H_STR) val = (uint32_t)(const_va + f->target);
        else val = (uint32_t)(text_va + im[f->target].thunk_off);
        val += (uint32_t)f->addend;
        if (!shared) {
            h32_patch_abs(arch, text, f->off, val, f->kind);
            continue;
        }
        if (arch == ARCH_RV32 && f->kind == HF_ABS_PAIR) {
            /* Convert LUI+ADDI into a PC-relative AUIPC+ADDI pair. */
            uint8_t *p = text + f->off;
            uint32_t rd = (h32get32(p) >> 7) & 31u;
            int32_t delta = (int32_t)val - (int32_t)((uint32_t)text_va + f->off);
            uint32_t hi = ((uint32_t)delta + 0x800u) >> 12;
            int32_t lo = delta - (int32_t)(hi << 12);
            uint32_t w1 = h32get32(p + 4);
            w1 = (w1 & 0x000fffffu) | (((uint32_t)lo & 0xfffu) << 20);
            h32put32(p, ((hi & 0xfffffu) << 12) | (rd << 7) | 0x17u);
            h32put32(p + 4, w1);
            continue;
        }
        uint32_t sym = h32_local_sym(file, dynsym_off, local_next++, val);
        uint32_t typ = 0, type2 = 0, off2 = 0;
        switch (arch) {
        case ARCH_ARM32:
            if (f->kind == HF_ABS_MOVW) {
                uint8_t *p = text + f->off;
                h32put32(p, h32get32(p) & ~0x000f0fffu);
                h32put32(p + 4, h32get32(p + 4) & ~0x000f0fffu);
                typ = 43; type2 = 44; off2 = f->off + 4;
            } else { typ = 2; h32put32(text + f->off, 0); } /* R_ARM_ABS32 */
            break;
        case ARCH_RV32:
            typ = 1; /* R_RISCV_32 */
            h32put32(text + f->off, 0);
            break;
        case ARCH_PPC32:
            if (f->kind == HF_ABS_PAIR) {
                h32put32be(text + f->off, h32get32be(text + f->off) & 0xffff0000u);
                h32put32be(text + f->off + 4, h32get32be(text + f->off + 4) & 0xffff0000u);
                typ = 6; type2 = 4; off2 = f->off + 6;
                ADD_REL((uint32_t)(text_va + f->off), sym, typ, 0);
                ADD_REL((uint32_t)(text_va + off2), sym, type2, 0);
            } else {
                h32put32be(text + f->off, 0);
                ADD_REL((uint32_t)(text_va + f->off), sym, 1, 0);
            }
            continue;
        case ARCH_MIPS32:
            if (f->kind == HF_ABS_PAIR) {
                h32put32be(text + f->off, h32get32be(text + f->off) & 0xffff0000u);
                h32put32be(text + f->off + 4, h32get32be(text + f->off + 4) & 0xffff0000u);
                ADD_REL((uint32_t)(text_va + f->off), sym, 5, 0);
                ADD_REL((uint32_t)(text_va + f->off + 4), sym, 6, 0);
            } else {
                h32put32be(text + f->off, 0);
                ADD_REL((uint32_t)(text_va + f->off), sym, 2, 0);
            }
            continue;
        case ARCH_OR1K:
            if (f->kind == HF_ABS_PAIR) {
                h32put32be(text + f->off, h32get32be(text + f->off) & 0xffff0000u);
                h32put32be(text + f->off + 4, h32get32be(text + f->off + 4) & 0xffff0000u);
                ADD_REL((uint32_t)(text_va + f->off), sym, 5, 0);
                ADD_REL((uint32_t)(text_va + f->off + 4), sym, 4, 0);
            } else {
                h32put32be(text + f->off, 0);
                ADD_REL((uint32_t)(text_va + f->off), sym, 1, 0);
            }
            continue;
        default: break;
        }
        ADD_REL((uint32_t)(text_va + f->off), sym, typ, 0);
        if (type2) ADD_REL((uint32_t)(text_va + off2), sym, type2, 0);
    }
    /* Shared thunk relocations. */
    if (shared && arch != ARCH_RV32) {
        for (uint32_t i = 0; i < nimp; i++) {
            uint32_t slot = (uint32_t)(got_va + im[i].got_off);
            uint32_t sym = h32_local_sym(file, dynsym_off, local_next++, slot);
            uint32_t th = (uint32_t)(text_va + im[i].thunk_off);
            if (arch == ARCH_ARM32) {
                h32put32(text + im[i].thunk_off + 8u, 0);
                ADD_REL(th + 8u, sym, 2, 0); /* literal word ABS32 */
            } else if (arch == ARCH_PPC32) {
                uint8_t *t = text + im[i].thunk_off;
                h32put32be(t, h32get32be(t) & 0xffff0000u);
                h32put32be(t + 4, h32get32be(t + 4) & 0xffff0000u);
                ADD_REL(th, sym, 6, 0);
                ADD_REL(th + 4u, sym, 4, 0);
            } else if (arch == ARCH_MIPS32) {
                uint8_t *t = text + im[i].thunk_off;
                h32put32be(t, h32get32be(t) & 0xffff0000u);
                h32put32be(t + 4, h32get32be(t + 4) & 0xffff0000u);
                ADD_REL(th, sym, 5, 0);
                ADD_REL(th + 4u, sym, 6, 0);
            } else if (arch == ARCH_OR1K) {
                uint8_t *t = text + im[i].thunk_off;
                h32put32be(t, h32get32be(t) & 0xffff0000u);
                h32put32be(t + 4, h32get32be(t + 4) & 0xffff0000u);
                ADD_REL(th, sym, 5, 0);
                ADD_REL(th + 4u, sym, 4, 0);
            }
        }
    }
    /* Data pointer initializers. */
    for (uint32_t i = 0; i < agg->nptr; i++) {
        H32Ptr *p = &agg->ptr[i];
        if (p->off + p->width > agg->data_len) continue;
        uint32_t val;
        if (p->space == H_CODE) val = (uint32_t)(text_va + p->target);
        else if (p->space == H_DATA) val = (uint32_t)(rw_va + p->target);
        else if (p->space == H_STR) val = (uint32_t)(const_va + p->target);
        else val = (uint32_t)(text_va + im[p->target].thunk_off);
        val += (uint32_t)p->addend;
        if (shared) {
            uint32_t sym = h32_local_sym(file, dynsym_off, local_next++, val);
            uint32_t typ = arch == ARCH_ARM32 ? 2u :
                           arch == ARCH_RV32 ? 1u :
                           arch == ARCH_PPC32 ? 1u :
                           arch == ARCH_MIPS32 ? 2u : 1u;
            ADD_REL((uint32_t)(rw_va + p->off), sym, typ, 0);
            /* field stays zero for loader-written value */
        } else if (h32_big_endian()) h32put32be(file + data_off + p->off, val);
        else h32put32(file + data_off + p->off, val);
    }
    /* Entry stub only for executables. */
    if (!shared) {
        uint32_t init_vas[64]; uint32_t ninits = 0;
        for (uint32_t i = 0; i < agg->ninits && ninits < 64; i++)
            init_vas[ninits++] = (uint32_t)(text_va + agg->inits[i]);
        uint32_t entry_len = h32_emit_entry(arch, file + text_off + entry_off, entry_size, agg,
                                            (uint32_t)(text_va + agg->main_off),
                                            (uint32_t)(text_va + im[start_idx].thunk_off),
                                            init_vas, ninits);
        if (entry_len > entry_size) { fprintf(stderr, "cfabric: ELF32 entry stub overflow\n"); return 1; }
    }
    /* Dynamic symbols, hash and relocations. */
    for (uint32_t i = 0; i < nimp; i++) {
        uint8_t *s = file + dynsym_off + (i + 1u) * 16u;
        h32e32(s, name_off[i]);
        s[12] = 0x10;
    }
    for (uint32_t i = 0; i < nexports; i++) {
        uint8_t *s = file + dynsym_off + (1u + nimp + i) * 16u;
        h32e32(s, exp_name_off[i]);
        bool tls = agg->sym[exports[i].sym].is_tls;
        s[12] = (uint8_t)(0x10 | (tls ? 6 : exports[i].is_code ? 2 : 1));
        if (agg->sym[exports[i].sym].tls_protected) s[13] = 3; /* STV_PROTECTED */
        h32e16(s + 14, 1);
        uint32_t val = exports[i].offset;
        if (!tls) val += (uint32_t)(exports[i].is_code ? text_va : rw_va);
        h32e32(s + 4, val);
    }
    for (uint32_t i = 0; i < agg->nsym; i++) {
        if (tls_dynidx[i] < tls_dyn_base) continue;
        uint8_t *s = file + dynsym_off + tls_dynidx[i] * 16u;
        h32e32(s, 0);
        h32e32(s + 4, agg->sym[i].offset);
        h32e32(s + 8, 0);
        s[12] = 0x06; /* STB_LOCAL, STT_TLS */
        s[13] = 0;
        h32e16(s + 14, 1);
    }
    uint32_t *buckets = calloc(nbucket, 4), *chains = calloc(nsyms, 4);
    if (!buckets || !chains) cf_die(0, "out of memory");
    for (uint32_t idx = 1; idx <= nimp + nexports; idx++) {
        const char *nm = idx <= nimp ? im[idx - 1].name : exports[idx - 1 - nimp].name;
        uint32_t h = 0;
        for (const char *q = nm; *q; q++) {
            h = (h << 4) + (uint8_t)*q;
            uint32_t g = h & 0xf0000000u;
            if (g) h ^= g >> 24;
            h &= ~g;
        }
        uint32_t b = h % nbucket;
        chains[idx] = buckets[b]; buckets[b] = idx;
    }
    h32e32(file + hash_off, nbucket);
    h32e32(file + hash_off + 4, nsyms);
    for (uint32_t i = 0; i < nbucket; i++) h32e32(file + hash_off + 8 + i * 4, buckets[i]);
    for (uint32_t i = 0; i < nsyms; i++)
        h32e32(file + hash_off + 8 + nbucket * 4 + i * 4, chains[i]);
    free(buckets); free(chains);
    if (!shared) {
        for (uint32_t i = 0; i < nimp; i++) {
            uint8_t *r = file + rela_off + i * 12u;
            h32e32(r, (uint32_t)(got_va + im[i].got_off));
            h32e32(r + 4, ((i + 1u) << 8) | h32_glob_dat_type());
            h32e32(r + 8, 0);
        }
        /* R_RISCV_TLS_TPREL32 or R_ARM_TLS_TPOFF32. */
        uint32_t tls_type = arch == ARCH_RV32 ? 10u : 19u;
        for (uint32_t i = 0; i < agg->nsym; i++) {
            uint32_t slot = agg->sym[i].tls_slot;
            if (slot == UINT32_MAX) continue;
            uint8_t *r = file + rela_off + (nimp + slot) * 12u;
            h32e32(r, (uint32_t)(tls_got_va + slot * 4u));
            h32e32(r + 4, (tls_dynidx[i] << 8) | tls_type);
            h32e32(r + 8, 0);
        }
    }
    uint8_t *dyn = file + data_off + dynamic_rel;
    uint32_t dv[14][2]; unsigned di = 0;
    dv[di][0] = 1; dv[di++][1] = needed_off;
    if (add_libm) { dv[di][0] = 1; dv[di++][1] = libm_needed_off; }
    if (shared) { dv[di][0] = 14; dv[di++][1] = soname_off; }
    dv[di][0] = 4; dv[di++][1] = (uint32_t)hash_va;
    dv[di][0] = 5; dv[di++][1] = (uint32_t)dynstr_va;
    dv[di][0] = 6; dv[di++][1] = (uint32_t)dynsym_va;
    dv[di][0] = 10; dv[di++][1] = dlen;
    dv[di][0] = 11; dv[di++][1] = 16;
    if (shared) {
        if (h32_use_rela()) {
            dv[di][0] = 7; dv[di++][1] = (uint32_t)rela_va;
            dv[di][0] = 8; dv[di++][1] = rela_size;
            dv[di][0] = 9; dv[di++][1] = 12;
        } else {
            dv[di][0] = 17; dv[di++][1] = (uint32_t)rela_va;
            dv[di][0] = 18; dv[di++][1] = rela_size;
            dv[di][0] = 19; dv[di++][1] = 8;
        }
        if (nrel > nimp) { dv[di][0] = 22; dv[di++][1] = 0; }
        else { dv[di][0] = 22; dv[di++][1] = 0; }
        dv[di][0] = 0; dv[di++][1] = 0;
    } else {
        dv[di][0] = 7; dv[di++][1] = (uint32_t)rela_va;
        dv[di][0] = 8; dv[di++][1] = rela_size;
        dv[di][0] = 9; dv[di++][1] = 12;
        dv[di][0] = 0; dv[di++][1] = 0;
    }
    for (unsigned i = 0; i < ndyn && i < di; i++) {
        h32e32(dyn + i * 8u, dv[i][0]);
        h32e32(dyn + i * 8u + 4, dv[i][1]);
    }
    #define PH32(p_, type_, flags_, off_, va_, fsz_, msz_, al_) do { \
        uint8_t *_p = (p_); memset(_p, 0, 32); \
        h32e32(_p + 0, (type_)); h32e32(_p + 4, (off_)); \
        h32e32(_p + 8, (uint32_t)(va_)); h32e32(_p + 12, (uint32_t)(va_)); \
        h32e32(_p + 16, (fsz_)); h32e32(_p + 20, (msz_)); \
        h32e32(_p + 24, (flags_)); h32e32(_p + 28, (al_)); \
    } while (0)
    uint8_t *ph = file + 52;
    unsigned phi = 0;
    if (shared) {
        PH32(ph + phi++ * 32, 1, 5, 0, base, rx_end, h32align(rx_end, 0x1000u), 0x1000u);
        PH32(ph + phi++ * 32, 1, 6, data_off, rw_va, rw_file_size, rw_memsz, 0x1000u);
        PH32(ph + phi++ * 32, 2, 6, data_off + dynamic_rel, dynamic_va, dynamic_size, dynamic_size, 4);
    } else {
        PH32(ph + phi++ * 32, 3, 4, interp_off, (uint64_t)base + interp_off, interp_size, interp_size, 1);
        PH32(ph + phi++ * 32, 1, 5, 0, base, rx_end, h32align(rx_end, 0x1000u), 0x1000u);
        PH32(ph + phi++ * 32, 1, 6, data_off, rw_va, rw_file_size, rw_memsz, 0x1000u);
        PH32(ph + phi++ * 32, 2, 6, data_off + dynamic_rel, dynamic_va, dynamic_size, dynamic_size, 4);
    }
    if (has_tls)
        PH32(ph + phi++ * 32, 7, 4, tls_file_off, tls_va, agg->tls_size, agg->tls_size, 16);
    PH32(ph + phi++ * 32, 0x6474e551u, 6, 0, 0, 0, 0, 16);
    #undef PH32
    static const uint8_t ident[16] = {0x7f, 'E', 'L', 'F', 1, 1, 1, 0};
    memcpy(file, ident, 7);
    file[7] = cf_elf_osabi_byte();
    file[5] = h32_big_endian() ? 2 : 1;
    h32e16(file + 16, shared ? 3 : 2);
    h32e16(file + 18, h32_e_machine());
    h32e32(file + 20, 1);
    h32e32(file + 24, shared ? 0 : (uint32_t)entry_va);
    h32e32(file + 28, 52);
    h32e32(file + 32, 0);
    h32e32(file + 36, h32_e_flags());
    h32e16(file + 40, 52);
    h32e16(file + 42, 32);
    h32e16(file + 44, phnum);
    h32e16(file + 46, 40);
    h32e16(file + 48, 0);
    h32e16(file + 50, 0);
    FILE *out = fopen(path, "wb");
    bool ok = out && fwrite(file, 1, (size_t)file_size, out) == (size_t)file_size &&
              fclose(out) == 0;
    if (!ok) fprintf(stderr, "cfabric: cannot write '%s'\n", path);
    free(file); free(dynstr); free(name_off); free(exp_name_off); free(im); free(exports);
    free(tls_dynidx);
    #undef ADD_REL
    return ok ? 0 : 1;
}


int cf_elf32_hosted_write(const char *path) {
    H32Agg agg;
    memset(&agg, 0, sizeof(agg));
    if (h32_snapshot(&agg)) { h32_free(&agg); return 1; }
    int rc = h32_write_exec(&agg, path, false, NULL);
    h32_free(&agg);
    return rc;
}

int cf_elf32_hosted_write_shared(const char *path, const char *soname) {
    H32Agg agg;
    memset(&agg, 0, sizeof(agg));
    if (h32_snapshot(&agg)) { h32_free(&agg); return 1; }
    int rc = h32_write_exec(&agg, path, true, soname);
    h32_free(&agg);
    return rc;
}

int cf_elf32_hosted_link_files(const char *const *paths, int count, const char *out_path,
                               bool shared) {
    if (count <= 0) cf_die(0, "--link requires at least one input file");
    H32Agg agg;
    memset(&agg, 0, sizeof(agg));
    uint32_t saved = g_cf.cli_flags;
    g_cf.cli_flags &= ~CLI_HOSTED_EXE;
    g_cf.cli_flags |= CLI_HOSTED_OBJ;
    if (shared) g_cf.cli_flags |= CLI_PIC | CLI_SHARED;
    for (int i = 0; i < count; i++) {
        size_t n = strlen(paths[i]);
        if (!((n >= 2 && !strcmp(paths[i] + n - 2, ".c")) ||
              (n >= 2 && !strcmp(paths[i] + n - 2, ".i"))))
            cf_die(0, "self-contained linking supports C sources only ('%s')", paths[i]);
        const char *src = cf_load_source(paths[i]);
        if (!src) { fprintf(stderr, "%s\n", g_cf.last_err); h32_free(&agg); g_cf.cli_flags = saved; return 1; }
        cf_frontend_compile(CF_LANG_C, src, paths[i]);
        if (h32_snapshot(&agg)) { h32_free(&agg); g_cf.cli_flags = saved; return 1; }
    }
    g_cf.cli_flags = saved;
    int rc = h32_write_exec(&agg, out_path, shared, out_path);
    h32_free(&agg);
    if (rc == 0) chmod(out_path, 0755);
    return rc;
}
