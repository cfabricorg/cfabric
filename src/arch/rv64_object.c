/* Self-contained RV64 ELF64 relocatable object writer.
 *
 * The RV64 backend emits position-independent auipc+addi/load pairs for
 * global, string, core and extern references and records each pair's offset
 * through cf_object_add_ref().  This writer snapshots one translation unit,
 * serializes .text/.rodata/.data, and emits ELF64 RELA relocations for those
 * pairs and for symbolic pointer initializers without invoking any external
 * assembler or linker. */
#include "cfabric_ir.h"
#include "arch/object.h"
#include "cf_elf.h"
#include "dwarf.h"
#include "frontend/frontend.h"
#include "rt_core.h"
#include "util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

typedef struct {
    uint32_t off, lo_off, add_off;
    uint8_t  space;   /* 0 code, 1 data, 2 string, 3 extern, 4 TLS sym */
    uint8_t  is_var, got, call, tls; /* tls: 1 IE, 2 GD, 3 TLSDESC */
    uint32_t target, tls_slot, tlsgd_slot, tlsdesc_slot;
    uint8_t  tls_leader; /* first reference owning a GD/TLSDESC GOT pair */
    char    *name;
    uint8_t  reg;
} Rv64Ref;

typedef struct {
    uint32_t off;
    uint8_t  space, width, init_kind, is_var;
    uint32_t target;
    int64_t  addend;
    char    *name;
} Rv64Ptr;

typedef struct {
    char    *name;
    uint8_t  is_code, is_static, is_export, is_tls, is_tbss, other;
    uint32_t offset;
    uint32_t size;
} Rv64Sym;

typedef struct {
    uint8_t *code; uint32_t code_len, code_cap;
    uint8_t *data; uint32_t data_len, data_cap;
    uint8_t *str;  uint32_t str_len,  str_cap;
    uint8_t *tdata; uint32_t tdata_len, tdata_cap;
    uint32_t tbss_size, tls_align;
    Rv64Ref *refs; uint32_t nref, ref_cap;
    Rv64Ptr *ptr;  uint32_t nptr, ptr_cap;
    Rv64Sym *sym;  uint32_t nsym, sym_cap;
    uint32_t *inits; uint32_t ninits, init_cap;
    uint32_t main_off;
    bool has_main;
} Rv64Agg;

typedef struct {
    uint8_t *buf; uint32_t size, cap, cursor;
    Rv64Ptr *ptrs; uint32_t nptr, cap_ptr;
    bool skip;
} Rv64DataBuild;

static void *rv64grow(void *p, uint32_t *cap, uint32_t need, size_t item) {
    if (need <= *cap) return p;
    uint32_t n = *cap ? *cap : 16;
    while (n < need) n *= 2;
    void *q = realloc(p, (size_t)n * item);
    if (!q) cf_die(0, "cannot allocate RV64 object buffer");
    *cap = n;
    return q;
}
static uint32_t rv64append(uint8_t **buf, uint32_t *len, uint32_t *cap,
                           const void *src, uint32_t n) {
    *buf = rv64grow(*buf, cap, *len + n, 1);
    uint32_t at = *len;
    if (n) memcpy(*buf + at, src, n);
    *len += n;
    return at;
}
static uint32_t rv64align(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }
static void rv64put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void rv64put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void rv64put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static char *rv64strdup(const char *s) {
    size_t n = strlen(s ? s : "") + 1;
    char *r = malloc(n);
    if (!r) cf_die(0, "out of memory");
    memcpy(r, s ? s : "", n);
    return r;
}
static const char *rv64_extern_name(const ExternFn *ef) {
    return ef->asm_label ? g_cf.str_pool + ef->asm_label - 1 : ef->name;
}

static void rv64_need(Rv64DataBuild *d, uint32_t limit) {
    if (limit <= d->size) return;
    d->buf = realloc(d->buf, limit ? limit : 1);
    if (!d->buf) cf_die(0, "cannot allocate RV64 data");
    memset(d->buf + d->size, 0, limit - d->size);
    d->size = limit;
}
static void rv64d_begin(void *ctx, const GlobalVar *var, bool initialized) {
    Rv64DataBuild *d = ctx; (void)initialized;
    d->skip = var->thread_local;
    d->cursor = var->data_off;
    if (!d->skip) rv64_need(d, d->cursor);
}
static void rv64d_zeros(void *ctx, uint32_t count) {
    Rv64DataBuild *d = ctx;
    if (d->skip) { d->cursor += count; return; }
    rv64_need(d, d->cursor + count); d->cursor += count;
}
static void rv64d_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    Rv64DataBuild *d = ctx;
    if (d->skip) { d->cursor += count; return; }
    rv64_need(d, d->cursor + count);
    if (bytes) memcpy(d->buf + d->cursor, bytes, count);
    d->cursor += count;
}
static void rv64d_pointer(void *ctx, const GlobalInit *init) {
    Rv64DataBuild *d = ctx;
    uint32_t width = cf_mem_width(init->mem_kind);
    if (d->skip) { d->cursor += width; return; }
    rv64_need(d, d->cursor + width);
    d->ptrs = rv64grow(d->ptrs, &d->cap_ptr, d->nptr + 1, sizeof(*d->ptrs));
    d->ptrs[d->nptr++] = (Rv64Ptr){d->cursor, 0, (uint8_t)width,
                                   (uint8_t)init->sym_kind, 0, init->sym_id,
                                   init->val, NULL};
    d->cursor += width;
}
static void rv64d_static_bss(void *ctx, uint32_t size) { (void)ctx; (void)size; }
static const CfObjectGlobals rv64_data_writer = {
    rv64d_begin, rv64d_zeros, rv64d_bytes, rv64d_pointer, NULL, rv64d_static_bss
};

typedef struct {
    uint8_t *tdata;
    uint32_t tdata_size, tdata_cap, tbss_size, align;
    uint32_t *loff;
    uint8_t *ltbss;
    uint32_t cursor;
    int current;
    bool skip;
} Rv64TlsUnit;

static void rv64_tls_need(Rv64TlsUnit *u, uint32_t limit) {
    if (limit <= u->tdata_cap) return;
    uint32_t cap = u->tdata_cap ? u->tdata_cap : 64;
    while (cap < limit) cap *= 2;
    uint8_t *grown = realloc(u->tdata, cap);
    if (!grown) cf_die(0, "cannot allocate RV64 TLS template");
    memset(grown + u->tdata_cap, 0, cap - u->tdata_cap);
    u->tdata = grown;
    u->tdata_cap = cap;
}

static void rv64_tls_begin(void *ctx, const GlobalVar *var, bool initialized) {
    Rv64TlsUnit *u = ctx;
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
        uint32_t off = rv64align(u->tdata_size, align);
        uint32_t end = off + var->byte_size;
        rv64_tls_need(u, end);
        if (end > u->tdata_size) memset(u->tdata + u->tdata_size, 0, end - u->tdata_size);
        u->tdata_size = end;
        u->loff[id] = off;
        u->ltbss[id] = 0;
        u->cursor = off;
    } else {
        uint32_t off = rv64align(u->tbss_size, align);
        u->tbss_size = off + var->byte_size;
        u->loff[id] = off;
        u->ltbss[id] = 1;
        u->cursor = off;
    }
    u->current = (int)id;
    u->skip = false;
}

static void rv64_tls_zeros(void *ctx, uint32_t count) {
    Rv64TlsUnit *u = ctx;
    if (u->skip) return;
    if (!u->ltbss[u->current]) {
        rv64_tls_need(u, u->cursor + count);
        memset(u->tdata + u->cursor, 0, count);
    }
    u->cursor += count;
}

static void rv64_tls_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    Rv64TlsUnit *u = ctx;
    if (u->skip) return;
    if (!u->ltbss[u->current]) {
        rv64_tls_need(u, u->cursor + count);
        if (bytes) memcpy(u->tdata + u->cursor, bytes, count);
        else memset(u->tdata + u->cursor, 0, count);
    }
    u->cursor += count;
}

static void rv64_tls_pointer(void *ctx, const GlobalInit *init) {
    Rv64TlsUnit *u = ctx;
    (void)init;
    if (!u->skip)
        cf_die(0, "pointer initializers in RV64 TLS templates are unsupported by this writer");
}

static const CfObjectGlobals rv64_tls_writer = {
    rv64_tls_begin, rv64_tls_zeros, rv64_tls_bytes, rv64_tls_pointer, NULL, NULL
};

static int rv64_snapshot(Rv64Agg *agg) {
    Rv64DataBuild xd = {0};
    rv64_need(&xd, g_cf.data_used);
    if (!cf_object_write_globals(&xd, &rv64_data_writer)) {
        free(xd.buf); free(xd.ptrs); return 1;
    }
    Rv64TlsUnit tu = {0};
    uint32_t nglob = g_cf.global_count ? g_cf.global_count : 1;
    tu.loff = malloc(nglob * sizeof(*tu.loff));
    tu.ltbss = calloc(nglob, 1);
    if (!tu.loff || !tu.ltbss) cf_die(0, "cannot allocate RV64 TLS layout");
    for (uint32_t i = 0; i < nglob; i++) tu.loff[i] = UINT32_MAX;
    if (!cf_object_write_globals(&tu, &rv64_tls_writer)) {
        free(xd.buf); free(xd.ptrs); free(tu.tdata); free(tu.loff); free(tu.ltbss);
        return 1;
    }
    uint32_t code_base = rv64append(&agg->code, &agg->code_len, &agg->code_cap,
                                    g_cf.jit_buf, g_cf.jit_len);
    uint32_t str_base = rv64append(&agg->str, &agg->str_len, &agg->str_cap,
                                   g_cf.str_pool, g_cf.str_used);
    uint32_t data_base = rv64append(&agg->data, &agg->data_len, &agg->data_cap,
                                    xd.buf, xd.size);
    uint32_t tls_align = tu.align ? tu.align : 1;
    if (tls_align > agg->tls_align) agg->tls_align = tls_align;
    uint32_t td_base = agg->tdata_len, tb_base = agg->tbss_size;
    if (tu.tdata_size) {
        td_base = rv64align(agg->tdata_len, tls_align);
        uint8_t z[16] = {0};
        while (agg->tdata_len < td_base) {
            uint32_t n = td_base - agg->tdata_len > 16 ? 16 : td_base - agg->tdata_len;
            rv64append(&agg->tdata, &agg->tdata_len, &agg->tdata_cap, z, n);
        }
        rv64append(&agg->tdata, &agg->tdata_len, &agg->tdata_cap, tu.tdata, tu.tdata_size);
    }
    if (tu.tbss_size) {
        tb_base = rv64align(agg->tbss_size, tls_align);
        agg->tbss_size = tb_base + tu.tbss_size;
    }
    uint32_t *gid_sym = malloc(nglob * sizeof(*gid_sym));
    if (!gid_sym) cf_die(0, "cannot allocate RV64 TLS map");
    for (uint32_t i = 0; i < nglob; i++) gid_sym[i] = UINT32_MAX;

    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (!core->is_defined || !cf_core_has_body(core)) continue;
        Rv64Sym s;
        memset(&s, 0, sizeof(s));
        if (core->is_static || core->extern_inline) {
            char local[48];
            snprintf(local, sizeof(local), "cf.local.fn.%u", i);
            s.name = rv64strdup(local);
        } else s.name = rv64strdup(core->name);
        s.is_code = 1;
        s.is_static = (core->is_static || core->extern_inline) ? 1 : 0;
        s.is_export = (!(core->is_static || core->extern_inline) && !strstr(s.name, "__cf_")) ? 1 : 0;
        s.offset = code_base + core->jit_offset;
        agg->sym = rv64grow(agg->sym, &agg->sym_cap, agg->nsym + 1, sizeof(*agg->sym));
        agg->sym[agg->nsym++] = s;
        if ((int)g_cf.main_core_id == (int)i) {
            agg->main_off = s.offset;
            agg->has_main = true;
        }
        if ((int)g_cf.init_core_id == (int)i) {
            agg->inits = rv64grow(agg->inits, &agg->init_cap, agg->ninits + 1, sizeof(*agg->inits));
            agg->inits[agg->ninits++] = s.offset;
        }
    }
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        const GlobalVar *var = &g_cf.globals[i];
        if (var->replacement) continue;
        if (var->thread_local && tu.loff[i] == UINT32_MAX) continue;
        Rv64Sym s;
        memset(&s, 0, sizeof(s));
        if (var->is_static) {
            char local[64];
            snprintf(local, sizeof(local), "cf.local.%s.%u.%u",
                     var->thread_local ? "tls" : "data", code_base, i);
            s.name = rv64strdup(local);
        } else s.name = rv64strdup(var->name);
        s.is_static = var->is_static ? 1 : 0;
        s.is_export = (!var->is_static && !strstr(s.name, "__cf_")) ? 1 : 0;
        if (var->thread_local) {
            s.is_tls = 1;
            s.other = var->visibility == VIS_HIDDEN ? STV_HIDDEN :
                      var->visibility == VIS_INTERNAL ? STV_INTERNAL :
                      var->visibility == VIS_PROTECTED ? STV_PROTECTED : STV_DEFAULT;
            if (s.other == STV_HIDDEN || s.other == STV_INTERNAL) s.is_export = 0;
            s.is_tbss = tu.ltbss[i];
            s.offset = (s.is_tbss ? tb_base : td_base) + tu.loff[i];
            s.size = var->byte_size;
        } else {
            s.offset = data_base + var->data_off;
        }
        gid_sym[i] = agg->nsym;
        agg->sym = rv64grow(agg->sym, &agg->sym_cap, agg->nsym + 1, sizeof(*agg->sym));
        agg->sym[agg->nsym++] = s;
    }

    for (size_t i = 0; i < cf_object_ref_count(); i++) {
        uint32_t off, target;
        enum CfObjectTarget kind;
        unsigned reg;
        cf_object_ref_get(i, &off, &kind, &target, &reg);
        Rv64Ref rec;
        memset(&rec, 0, sizeof(rec));
        rec.off = code_base + off;
        rec.lo_off = rec.off + 4u;
        rec.reg = (uint8_t)(reg & 31u);
        switch (kind) {
        case CF_OBJ_CORE:
            rec.space = 0;
            rec.target = code_base + g_cf.cores[target].jit_offset;
            rec.got = cf_preemptible_function(&g_cf.cores[target]) ? 1 : 0;
            break;
        case CF_OBJ_GLOBAL:
            rec.space = 1;
            rec.target = data_base + target;
            break;
        case CF_OBJ_STRING:
            rec.space = 2;
            rec.target = str_base + target;
            break;
        case CF_OBJ_EXTERN:
            if (target >= g_cf.extern_count) { free(xd.buf); free(xd.ptrs); return 1; }
            rec.space = 3;
            rec.got = 1;
            rec.is_var = g_cf.externs[target].is_var ? 1 : 0;
            rec.name = rv64strdup(rv64_extern_name(&g_cf.externs[target]));
            break;
        case CF_OBJ_TLS_GLOBAL: {
            uint32_t def = cf_global_definition(target);
            if (def >= g_cf.global_count || gid_sym[def] == UINT32_MAX) {
                free(xd.buf); free(xd.ptrs); return 1;
            }
            rec.space = 4;
            rec.got = 1;
            rec.tls = 1;
            rec.target = gid_sym[def];
            break;
        }
        case CF_OBJ_TLS_EXTERN:
            if (target >= g_cf.extern_count) { free(xd.buf); free(xd.ptrs); return 1; }
            rec.space = 3;
            rec.got = 1;
            rec.tls = 1;
            rec.is_var = 1;
            rec.name = rv64strdup(rv64_extern_name(&g_cf.externs[target]));
            break;
        case CF_OBJ_TLSGD_GLOBAL: {
            uint32_t def = cf_global_definition(target);
            if (def >= g_cf.global_count || gid_sym[def] == UINT32_MAX) {
                free(xd.buf); free(xd.ptrs); return 1;
            }
            rec.tls = 2;
            rec.space = 4;
            rec.target = gid_sym[def];
            break;
        }
        case CF_OBJ_TLSGD_EXTERN:
            if (target >= g_cf.extern_count) { free(xd.buf); free(xd.ptrs); return 1; }
            rec.tls = 2;
            rec.space = 3;
            rec.is_var = 1;
            rec.name = rv64strdup(rv64_extern_name(&g_cf.externs[target]));
            break;
        case CF_OBJ_TLSDESC_GLOBAL: {
            uint32_t def = cf_global_definition(target);
            if (def >= g_cf.global_count || gid_sym[def] == UINT32_MAX) {
                free(xd.buf); free(xd.ptrs); return 1;
            }
            rec.tls = 3;
            rec.space = 4;
            rec.target = gid_sym[def];
            rec.add_off = rec.off + 8u;
            break;
        }
        case CF_OBJ_TLSDESC_EXTERN:
            if (target >= g_cf.extern_count) { free(xd.buf); free(xd.ptrs); return 1; }
            rec.tls = 3;
            rec.space = 3;
            rec.is_var = 1;
            rec.name = rv64strdup(rv64_extern_name(&g_cf.externs[target]));
            rec.add_off = rec.off + 8u;
            break;
        default:
            free(xd.buf); free(xd.ptrs); return 1;
        }
        agg->refs = rv64grow(agg->refs, &agg->ref_cap, agg->nref + 1, sizeof(*agg->refs));
        agg->refs[agg->nref++] = rec;
    }

    for (uint32_t i = 0; i < xd.nptr; i++) {
        Rv64Ptr rec = xd.ptrs[i];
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
            rec.target = code_base + cf_rv64_label_offset(rec.target);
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
            rec.is_var = ef->is_var ? 1 : 0;
            rec.name = rv64strdup(rv64_extern_name(ef));
            break;
        }
        default: break;
        }
        agg->ptr = rv64grow(agg->ptr, &agg->ptr_cap, agg->nptr + 1, sizeof(*agg->ptr));
        agg->ptr[agg->nptr++] = rec;
    }
    free(gid_sym);
    free(tu.tdata); free(tu.loff); free(tu.ltbss);
    free(xd.buf); free(xd.ptrs);
    return 0;
}

static void rv64_free_agg(Rv64Agg *agg) {
    free(agg->code); free(agg->data); free(agg->str); free(agg->tdata);
    for (uint32_t i = 0; i < agg->nref; i++) free(agg->refs[i].name);
    for (uint32_t i = 0; i < agg->nptr; i++) free(agg->ptr[i].name);
    for (uint32_t i = 0; i < agg->nsym; i++) free(agg->sym[i].name);
    free(agg->refs); free(agg->ptr); free(agg->sym); free(agg->inits);
    memset(agg, 0, sizeof(*agg));
}

/* --- Self-contained RV64 ELF64 executable and shared-library writer ----- */
typedef struct {
    char name[CF_IDENT_SIZE];
    uint8_t tls_ie, tls_gd, tls_desc;
} Rv64Import;

typedef struct {
    uint8_t *p;
    size_t len, cap;
} Rv64Buf;

static uint32_t rv64_import_idx(Rv64Import **imports, uint32_t *nimports,
                                uint32_t *cap, const char *name) {
    for (uint32_t i = 0; i < *nimports; i++)
        if (!(*imports)[i].tls_ie && !(*imports)[i].tls_gd &&
            !(*imports)[i].tls_desc && !strcmp((*imports)[i].name, name)) return i;
    if (*nimports == *cap) {
        *cap *= 2;
        Rv64Import *grown = realloc(*imports, (size_t)*cap * sizeof(*grown));
        if (!grown) cf_die(0, "out of memory");
        *imports = grown;
    }
    uint32_t idx = (*nimports)++;
    memset(&(*imports)[idx], 0, sizeof((*imports)[idx]));
    snprintf((*imports)[idx].name, CF_IDENT_SIZE, "%s", name);
    return idx;
}

static void rv64_buf_grow(Rv64Buf *b, size_t need) {
    if (b->len + need <= b->cap) return;
    size_t cap = b->cap ? b->cap : 64;
    while (b->len + need > cap) cap *= 2;
    b->p = realloc(b->p, cap);
    if (!b->p) cf_die(0, "out of memory");
    b->cap = cap;
}
static uint32_t rv64_buf_cstr(Rv64Buf *b, const char *s) {
    size_t n = strlen(s) + 1;
    rv64_buf_grow(b, n);
    uint32_t at = (uint32_t)b->len;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    return at;
}
static uint32_t rv64_enc_i(int32_t imm, uint32_t rs1, uint32_t funct3,
                           uint32_t rd, uint32_t opcode) {
    return (((uint32_t)imm & 0xfffu) << 20) | ((rs1 & 31u) << 15) |
           ((funct3 & 7u) << 12) | ((rd & 31u) << 7) | (opcode & 0x7fu);
}
static uint32_t rv64_enc_s(int32_t imm, uint32_t rs2, uint32_t rs1,
                           uint32_t funct3, uint32_t opcode) {
    uint32_t u = (uint32_t)imm;
    return (((u >> 5) & 0x7fu) << 25) | ((rs2 & 31u) << 20) |
           ((rs1 & 31u) << 15) | ((funct3 & 7u) << 12) |
           ((u & 0x1fu) << 7) | (opcode & 0x7fu);
}
static uint32_t rv64_enc_r(uint32_t funct7, uint32_t rs2, uint32_t rs1,
                           uint32_t funct3, uint32_t rd, uint32_t opcode) {
    return ((funct7 & 0x7fu) << 25) | ((rs2 & 31u) << 20) |
           ((rs1 & 31u) << 15) | ((funct3 & 7u) << 12) |
           ((rd & 31u) << 7) | (opcode & 0x7fu);
}
static uint32_t rv64_enc_b(int32_t off, uint32_t rs2, uint32_t rs1, uint32_t funct3) {
    uint32_t u = (uint32_t)off;
    uint32_t b12 = (u >> 12) & 1u;
    uint32_t b10_5 = (u >> 5) & 0x3fu;
    uint32_t b4_1 = (u >> 1) & 0xfu;
    uint32_t b11 = (u >> 11) & 1u;
    return (b12 << 31) | (b10_5 << 25) | ((rs2 & 31u) << 20) |
           ((rs1 & 31u) << 15) | ((funct3 & 7u) << 12) |
           (b4_1 << 8) | (b11 << 7) | 0x63u;
}
static uint32_t rv64_enc_u(uint32_t imm20, uint32_t rd, uint32_t opcode) {
    return ((imm20 & 0xfffffu) << 12) | ((rd & 31u) << 7) | (opcode & 0x7fu);
}
static void rv64_phdr(uint8_t *p, uint32_t type, uint32_t flags, uint64_t off,
                      uint64_t vaddr, uint64_t filesz, uint64_t memsz, uint64_t align) {
    memset(p, 0, 56);
    rv64put32(p + 0, type);
    rv64put32(p + 4, flags);
    rv64put64(p + 8, off);
    rv64put64(p + 16, vaddr);
    rv64put64(p + 24, vaddr);
    rv64put64(p + 32, filesz);
    rv64put64(p + 40, memsz);
    rv64put64(p + 48, align);
}
static void rv64_pcrel_hi_lo(int64_t delta, uint32_t *hi20, int32_t *lo12) {
    int64_t hi = (delta + 0x800) >> 12;
    *hi20 = (uint32_t)hi & 0xfffffu;
    *lo12 = (int32_t)(delta - (hi << 12));
}
static int rv64_img_lookup(const Rv64Agg *agg, const char *name) {
    for (uint32_t i = 0; i < agg->nsym; i++)
        if (!agg->sym[i].is_static && !strcmp(agg->sym[i].name, name)) return (int)i;
    return -1;
}

typedef struct {
    char name[CF_IDENT_SIZE];
    uint8_t is_code, is_tls, is_tbss;
    uint32_t offset, size, sym;
} Rv64Export;

static int rv64_export_cmp(const void *a, const void *b) {
    return strcmp(((const Rv64Export *)a)->name, ((const Rv64Export *)b)->name);
}

static uint32_t rv64rd32(const uint8_t *p);

static int rv64_write_elf_image(Rv64Agg *agg, const char *path, bool shared,
                                const char *soname, CfDwarf *dbg) {
    if (!shared && !agg->has_main) {
        fprintf(stderr, "cfabric: --exe requires main()\n");
        return 1;
    }
    Rv64Import *imports = calloc(64, sizeof(*imports));
    uint32_t nimports = 0, imp_cap = 64;
    if (!imports) cf_die(0, "out of memory");
    bool freebsd_entry = !shared && g_cf.target_os == CF_OS_FREEBSD;
    bool netbsd_entry = !shared && g_cf.target_os == CF_OS_NETBSD;
    bool openbsd_entry = !shared && g_cf.target_os == CF_OS_OPENBSD;
    int cxa_atexit_idx = -1;
    uint32_t atexit_off = rv64align(agg->code_len, 4u);

    /* Resolve extern code references to definitions in the aggregate, or to
     * libc/libdl imports filled by R_RISCV_64 GOT relocations. */
    for (uint32_t i = 0; i < agg->nref; i++) {
        Rv64Ref *r = &agg->refs[i];
        if (r->tls) {
            if (r->space == 3) {
                int sid = rv64_img_lookup(agg, r->name);
                if (sid >= 0) {
                    if (!agg->sym[sid].is_tls) {
                        fprintf(stderr, "cfabric: TLS reference '%s' resolves to a non-TLS symbol\n",
                                r->name);
                        return 1;
                    }
                    r->space = 4;
                    r->target = (uint32_t)sid;
                } else {
                    if (openbsd_entry) {
                        fprintf(stderr, "cfabric: OpenBSD executable cannot import TLS symbol '%s'\n",
                                r->name);
                        free(imports);
                        return 1;
                    }
                    uint32_t idx = nimports;
                    for (uint32_t k = 0; k < nimports; k++)
                        if ((imports[k].tls_ie || imports[k].tls_gd || imports[k].tls_desc) &&
                            !strcmp(imports[k].name, r->name)) { idx = k; break; }
                    if (idx == nimports) {
                        if (nimports == imp_cap) {
                            imp_cap *= 2;
                            imports = realloc(imports, imp_cap * sizeof(*imports));
                            if (!imports) cf_die(0, "out of memory");
                        }
                        memset(&imports[nimports], 0, sizeof(imports[nimports]));
                        snprintf(imports[nimports].name, CF_IDENT_SIZE, "%s", r->name);
                        idx = nimports++;
                    }
                    if (r->tls == 3) imports[idx].tls_desc = 1;
                    else if (r->tls == 2) imports[idx].tls_gd = 1;
                    else imports[idx].tls_ie = 1;
                    r->space = 3;
                    r->target = idx;
                }
                r->got = 0;
            } else if (r->space != 4) {
                fprintf(stderr, "cfabric: invalid RV64 TLS reference\n");
                return 1;
            }
            continue;
        }
        if (r->space == 3) {
            int sid = rv64_img_lookup(agg, r->name);
            if (sid >= 0) {
                r->space = agg->sym[sid].is_code ? 0 : 1;
                r->target = agg->sym[sid].offset;
            } else if (!shared && g_cf.target_os == CF_OS_LINUX && !strcmp(r->name, "atexit")) {
                cxa_atexit_idx = (int)rv64_import_idx(&imports, &nimports, &imp_cap, "__cxa_atexit");
                r->space = 0;
                r->target = atexit_off;
            } else {
                r->space = 3;
                r->target = rv64_import_idx(&imports, &nimports, &imp_cap, r->name);
                r->got = 1;
            }
        }
    }
    for (uint32_t i = 0; i < agg->nptr; i++) {
        Rv64Ptr *p = &agg->ptr[i];
        if (p->space == 3) {
            int sid = rv64_img_lookup(agg, p->name);
            if (sid < 0 && !shared && g_cf.target_os == CF_OS_LINUX && !strcmp(p->name, "atexit")) {
                cxa_atexit_idx = (int)rv64_import_idx(&imports, &nimports, &imp_cap, "__cxa_atexit");
                p->space = 0;
                p->target = atexit_off;
                continue;
            }
            if (sid < 0) {
                fprintf(stderr, "cfabric: imported data pointer '%s' is not supported in RV64 ELF\n",
                        p->name);
                free(imports);
                return 1;
            }
            p->space = agg->sym[sid].is_code ? 0 : 1;
            p->target = agg->sym[sid].offset;
        }
    }

    if (!shared) {
        const char *entry_import = freebsd_entry ? "__libc_start1" :
                                   netbsd_entry ? "_libc_init" :
                                   openbsd_entry ? "_csu_finish" :
                                   "__libc_start_main";
        (void)rv64_import_idx(&imports, &nimports, &imp_cap, entry_import);
        if (netbsd_entry) {
            (void)rv64_import_idx(&imports, &nimports, &imp_cap, "exit");
            (void)rv64_import_idx(&imports, &nimports, &imp_cap, "atexit");
        } else if (openbsd_entry) {
            (void)rv64_import_idx(&imports, &nimports, &imp_cap, "exit");
        }
    }

    /* Export public symbols (shared libraries and executables, so shared
     * objects can resolve interposed symbols from the main program). */
    Rv64Export *exports = calloc(agg->nsym ? agg->nsym : 1, sizeof(*exports));
    uint32_t nexports = 0;
    if (!exports) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < agg->nsym; i++) {
        Rv64Sym *sym = &agg->sym[i];
        if (!sym->is_export || sym->is_static) continue;
        if (!strncmp(sym->name, "cf.", 3) || !strncmp(sym->name, ".L", 2)) continue;
        bool dup = false;
        for (uint32_t j = 0; j < nexports; j++)
            if (!strcmp(exports[j].name, sym->name)) { dup = true; break; }
        if (dup) continue;
        snprintf(exports[nexports].name, CF_IDENT_SIZE, "%s", sym->name);
        exports[nexports].is_code = sym->is_code ? 1 : 0;
        exports[nexports].is_tls = sym->is_tls ? 1 : 0;
        exports[nexports].is_tbss = sym->is_tbss ? 1 : 0;
        exports[nexports].offset = sym->offset;
        exports[nexports].size = sym->size;
        exports[nexports].sym = i;
        nexports++;
    }
    qsort(exports, nexports, sizeof(*exports), rv64_export_cmp);

    uint32_t *agg_dynsym = calloc(agg->nsym ? agg->nsym : 1, sizeof(*agg_dynsym));
    uint32_t *local_tls_syms = calloc(agg->nsym ? agg->nsym : 1, sizeof(*local_tls_syms));
    if (!agg_dynsym || !local_tls_syms) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < nexports; i++)
        if (exports[i].is_tls && exports[i].sym < agg->nsym)
            agg_dynsym[exports[i].sym] = 1u + nimports + i;
    uint32_t nvars = freebsd_entry ? 2u : (netbsd_entry ? 3u : 0u);
    uint32_t tls_local_base = 1u + nimports + nexports + nvars;
    uint32_t ntls_locals = 0;
    for (uint32_t i = 0; i < agg->nsym; i++) {
        if (!agg->sym[i].is_tls || agg_dynsym[i]) continue;
        agg_dynsym[i] = tls_local_base + ntls_locals;
        local_tls_syms[ntls_locals++] = i;
    }

    uint32_t tls_align = agg->tls_align ? agg->tls_align : 1;
    uint32_t tls_tbss_base = rv64align(agg->tdata_len, tls_align);
    uint32_t tls_memsz = tls_tbss_base + agg->tbss_size;
    bool has_tls_block = tls_memsz > 0;
    uint32_t *tls_sym_slot = malloc((agg->nsym ? agg->nsym : 1) * sizeof(*tls_sym_slot));
    if (!tls_sym_slot) cf_die(0, "cannot allocate RV64 TLS slots");
    for (uint32_t i = 0; i < (agg->nsym ? agg->nsym : 1); i++) tls_sym_slot[i] = UINT32_MAX;
    uint32_t ntls_defined = 0;
    uint32_t ntlsgd = 0, ntlsdesc = 0;
    uint32_t *tlsgd_sym = malloc((agg->nsym ? agg->nsym : 1u) * sizeof(*tlsgd_sym));
    uint32_t *tlsgd_imp = malloc((nimports ? nimports : 1u) * sizeof(*tlsgd_imp));
    uint32_t *tlsdesc_sym = malloc((agg->nsym ? agg->nsym : 1u) * sizeof(*tlsdesc_sym));
    uint32_t *tlsdesc_imp = malloc((nimports ? nimports : 1u) * sizeof(*tlsdesc_imp));
    if (!tlsgd_sym || !tlsgd_imp || !tlsdesc_sym || !tlsdesc_imp)
        cf_die(0, "cannot allocate RV64 TLS dedup tables");
    for (uint32_t i = 0; i < (agg->nsym ? agg->nsym : 1u); i++)
        tlsgd_sym[i] = tlsdesc_sym[i] = UINT32_MAX;
    for (uint32_t i = 0; i < (nimports ? nimports : 1u); i++)
        tlsgd_imp[i] = tlsdesc_imp[i] = UINT32_MAX;
    for (uint32_t i = 0; i < agg->nref; i++) {
        Rv64Ref *r = &agg->refs[i];
        r->tls_leader = 0;
        if (!r->tls) continue;
        if (r->space == 4) {
            if (r->target >= agg->nsym || !agg->sym[r->target].is_tls) {
                fprintf(stderr, "cfabric: invalid RV64 TLS symbol reference\n");
                return 1;
            }
            if (r->tls == 3) {
                if (tlsdesc_sym[r->target] == UINT32_MAX) {
                    tlsdesc_sym[r->target] = ntlsdesc++;
                    r->tls_leader = 1;
                }
                r->tlsdesc_slot = tlsdesc_sym[r->target];
            } else if (r->tls == 2) {
                if (tlsgd_sym[r->target] == UINT32_MAX) {
                    tlsgd_sym[r->target] = ntlsgd++;
                    r->tls_leader = 1;
                }
                r->tlsgd_slot = tlsgd_sym[r->target];
            } else {
                if (tls_sym_slot[r->target] == UINT32_MAX)
                    tls_sym_slot[r->target] = nimports + ntls_defined++;
                r->tls_slot = tls_sym_slot[r->target];
            }
        } else if (r->space == 3) {
            if (r->tls == 3) {
                if (tlsdesc_imp[r->target] == UINT32_MAX) {
                    tlsdesc_imp[r->target] = ntlsdesc++;
                    r->tls_leader = 1;
                }
                r->tlsdesc_slot = tlsdesc_imp[r->target];
            } else if (r->tls == 2) {
                if (tlsgd_imp[r->target] == UINT32_MAX) {
                    tlsgd_imp[r->target] = ntlsgd++;
                    r->tls_leader = 1;
                }
                r->tlsgd_slot = tlsgd_imp[r->target];
            } else {
                r->tls_slot = r->target;
            }
        } else {
            fprintf(stderr, "cfabric: invalid RV64 TLS reference\n");
            return 1;
        }
    }
    free(tlsgd_sym); free(tlsgd_imp); free(tlsdesc_sym); free(tlsdesc_imp);
    bool has_ie_tls_refs = ntls_defined > 0;
    for (uint32_t i = 0; i < nimports; i++) if (imports[i].tls_ie) has_ie_tls_refs = true;
    uint32_t got_gd_base = rv64align((nimports + ntls_defined) * 8u, 16u);
    uint32_t got_desc_base = rv64align(got_gd_base + ntlsgd * 16u, 16u);

    const char *libc_name = cf_elf_libc_soname();
    const char *soname_s = soname && *soname ? soname : "libcfabric.so";
    const char *interp = cf_elf_interp_path();
    uint32_t interp_size = shared ? 0u : (uint32_t)strlen(interp) + 1;

    bool add_libm = false;
    for (uint32_t i = 0; i < nimports; i++)
        if (cf_elf_symbol_needs_libm(imports[i].name)) { add_libm = true; break; }
    const char *libm_name = add_libm ? cf_elf_libm_soname() : NULL;
    add_libm = libm_name != NULL;
    Rv64Buf dynstr = {0};
    rv64_buf_grow(&dynstr, 1); dynstr.p[dynstr.len++] = 0;
    uint32_t needed_off = rv64_buf_cstr(&dynstr, libc_name);
    uint32_t libm_needed_off = 0;
    if (add_libm) libm_needed_off = rv64_buf_cstr(&dynstr, libm_name);
    uint32_t soname_off = 0;
    if (shared) soname_off = rv64_buf_cstr(&dynstr, soname_s);
    uint32_t *imp_name_off = calloc(nimports ? nimports : 1, sizeof(*imp_name_off));
    uint32_t *exp_name_off = calloc(nexports ? nexports : 1, sizeof(*exp_name_off));
    if (!imp_name_off || !exp_name_off) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < nimports; i++)
        imp_name_off[i] = rv64_buf_cstr(&dynstr, imports[i].name);
    for (uint32_t i = 0; i < nexports; i++)
        exp_name_off[i] = rv64_buf_cstr(&dynstr, exports[i].name);
    static const char *const var_names[3] = {"environ", "__progname", "__ps_strings"};
    uint32_t var_name_off[3] = {0, 0, 0};
    for (uint32_t i = 0; i < nvars; i++)
        var_name_off[i] = rv64_buf_cstr(&dynstr, var_names[i]);
    uint32_t *local_tls_name_off = calloc(ntls_locals ? ntls_locals : 1, sizeof(*local_tls_name_off));
    if (!local_tls_name_off) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < ntls_locals; i++)
        local_tls_name_off[i] = rv64_buf_cstr(&dynstr, agg->sym[local_tls_syms[i]].name);

    uint32_t code_size = agg->code_len;
    uint32_t entry_rel = rv64align(cxa_atexit_idx >= 0 ? atexit_off + 16u : code_size, 16u);
    uint32_t entry_size = shared ? 0u : 512u;
    uint32_t stubs_rel = shared ? entry_rel : rv64align(entry_rel + entry_size, 16u);
    uint32_t stub_size = nimports * 12u;
    uint32_t text_size = rv64align(stubs_rel + stub_size, 16u);
    uint32_t const_size = agg->str_len;
    uint32_t data_size = agg->data_len;
    uint32_t nrelative = shared ? agg->nptr : 0u;
    uint32_t note_size = openbsd_entry ? 24u : 0u;
    uint32_t phnum = (shared ? 4u : 5u) + (has_tls_block ? 1u : 0u) +
                     (openbsd_entry ? 2u : 0u); /* PT_PHDR + PT_NOTE */
    uint32_t hdr_size = 64u + phnum * 56u;
    uint32_t interp_off = hdr_size;
    uint32_t note_off = rv64align(interp_off + interp_size, 4u);
    uint32_t text_off_file = shared ? rv64align(hdr_size, 16u)
                                    : rv64align(note_off + note_size, 16u);
    uint64_t base = shared ? 0 : 0x400000ULL;
    uint32_t page = 0x1000u;
    uint64_t text_va = base + text_off_file;
    uint64_t entry_va = text_va + entry_rel;
    uint32_t const_off_file = rv64align(text_off_file + text_size, 16u);
    uint64_t const_va = base + const_off_file;
    if (dbg) cf_dwarf_add_text_base(dbg, text_va);
    const char *dpath = cf_debug_file_path();
    bool debug_split = dbg && dpath && *dpath;

    uint32_t dynstr_off = rv64align(const_off_file + const_size, 8u);
    uint32_t dynstr_len = (uint32_t)dynstr.len;
    uint32_t dynsym_off = rv64align(dynstr_off + dynstr_len, 8u);
    uint32_t nglobal_syms = nimports + nexports + nvars;
    uint32_t nsyms = 1u + nglobal_syms + ntls_locals;
    uint32_t dynsym_size = nsyms * 24u;
    uint32_t nbucket = nglobal_syms ? nglobal_syms : 1u;
    uint32_t hash_off = rv64align(dynsym_off + dynsym_size, 8u);
    uint32_t hash_size = 8u + nbucket * 4u + nsyms * 4u;
    uint32_t rela_off = rv64align(hash_off + hash_size, 8u);
    bool openbsd_exe = openbsd_entry;
    uint32_t nrela = nrelative + 2u * ntlsgd + ntlsdesc;
    for (uint32_t i = 0; i < nimports; i++) {
        if ((imports[i].tls_gd || imports[i].tls_desc) && !imports[i].tls_ie) continue;
        if (openbsd_exe && imports[i].tls_ie) continue;
        nrela++;
    }
    if (!openbsd_exe) nrela += ntls_defined;
    uint32_t rela_size = nrela * 24u;
    uint32_t rx_end = rv64align(rela_off + rela_size, 16u);

    uint32_t data_off_file = rv64align(rx_end, page);
    uint32_t got_size = got_desc_base + ntlsdesc * 16u;
    uint32_t exvars_rel = rv64align(got_size, 8u);
    uint32_t data_rel = rv64align(exvars_rel + nvars * 8u, 8u);
    uint32_t tls_place_align = tls_align > 8 ? tls_align : 8;
    uint32_t tls_rel = rv64align(data_rel + data_size, tls_place_align);
    uint32_t dynamic_rel = rv64align(tls_rel + agg->tdata_len, 8u);
    bool needs_static_tls = has_ie_tls_refs ||
        (shared && g_cf.target_os == CF_OS_OPENBSD && has_tls_block);
    uint32_t dynamic_size = ((shared ? 11u : 10u) + (add_libm ? 1u : 0u) +
        ((shared && needs_static_tls) ? 1u : 0u)) * 16u;
    uint32_t rw_file_size = dynamic_rel + dynamic_size;
    uint32_t rw_used = rw_file_size;
    if (tls_rel + tls_memsz > rw_used) rw_used = tls_rel + tls_memsz;
    uint32_t rw_memsz = rv64align(rw_used, page);
    uint64_t rw_va = base + data_off_file;
    uint64_t got_va = rw_va;
    uint64_t exvars_va = rw_va + exvars_rel;
    uint64_t data_va = rw_va + data_rel;
    uint64_t tls_va = rw_va + tls_rel;
    uint64_t dynamic_va = rw_va + dynamic_rel;
    uint64_t dynstr_va = base + dynstr_off, dynsym_va = base + dynsym_off;
    uint64_t hash_va = base + hash_off, rela_va = base + rela_off;
    uint64_t file_size = (uint64_t)data_off_file + rw_file_size;

    uint8_t *file = calloc((size_t)file_size, 1);
    if (!file) cf_die(0, "cannot allocate ELF image");
    if (!shared) memcpy(file + interp_off, interp, interp_size);
    if (note_size) {
        uint8_t *nt = file + note_off;
        rv64put32(nt + 0, 8u);            /* namesz: "OpenBSD\0" */
        rv64put32(nt + 4, 4u);            /* descsz */
        rv64put32(nt + 8, 1u);            /* NT_OPENBSD_IDENT */
        memcpy(nt + 12, "OpenBSD", 8);
        rv64put32(nt + 20, 0u);
    }
    uint8_t *text = file + text_off_file;
    if (code_size) memcpy(text, agg->code, code_size);
    if (const_size) memcpy(file + const_off_file, agg->str, const_size);
    if (data_size) memcpy(file + data_off_file + data_rel, agg->data, data_size);
    if (agg->tdata_len) memcpy(file + data_off_file + tls_rel, agg->tdata, agg->tdata_len);
    memcpy(file + dynstr_off, dynstr.p, dynstr.len);
    for (uint32_t i = 0; i < nvars; i++) {
        uint64_t initv = (i == 1u) ? (base + dynstr_off) : 0u;
        rv64put64(file + data_off_file + exvars_rel + i * 8u, initv);
    }
    uint64_t stubs_va = text_va + stubs_rel;
    if (cxa_atexit_idx >= 0) {
        /* Supply glibc's nonshared atexit wrapper. Keep fn in a0 and tail
         * call __cxa_atexit(fn, NULL, NULL) through its regular stub. */
        uint8_t *p = text + atexit_off;
        uint32_t hi; int32_t lo;
        rv64_pcrel_hi_lo((int64_t)stubs_rel + cxa_atexit_idx * 12 - (atexit_off + 8u), &hi, &lo);
        rv64put32(p, rv64_enc_i(0, 0, 0, 11, 0x13));      /* li a1, 0 */
        rv64put32(p + 4, rv64_enc_i(0, 0, 0, 12, 0x13));  /* li a2, 0 */
        rv64put32(p + 8, rv64_enc_u(hi, 5, 0x17));        /* auipc t0 */
        rv64put32(p + 12, rv64_enc_i(lo, 5, 0, 0, 0x67)); /* jr lo(t0) */
    }
    for (uint32_t i = 0; i < nimports; i++) {
        uint64_t slot = got_va + (uint64_t)i * 8u;
        uint64_t sv = stubs_va + (uint64_t)i * 12u;
        int64_t d = (int64_t)slot - (int64_t)sv;
        uint32_t hi; int32_t lo;
        rv64_pcrel_hi_lo(d, &hi, &lo);
        uint8_t *st = text + stubs_rel + i * 12u;
        rv64put32(st + 0, rv64_enc_u(hi, 5u, 0x17u));              /* auipc t0 */
        rv64put32(st + 4, rv64_enc_i(lo, 5u, 3u, 5u, 0x03u));      /* ld t0,lo(t0) */
        rv64put32(st + 8, rv64_enc_i(0, 5u, 0u, 0u, 0x67u));       /* jalr x0,0(t0) */
    }

    /* Patch the recorded auipc + addi/ld address pairs and call pairs. */
    for (uint32_t i = 0; i < agg->nref; i++) {
        Rv64Ref *r = &agg->refs[i];
        if (r->off + 4u > code_size) continue;
        if (r->call) {
            uint64_t target;
            if (r->space == 0) target = text_va + r->target;
            else if (r->space == 3)
                target = stubs_va + (uint64_t)r->target * 12u;
            else { free(file); free(imports); free(exports); free(dynstr.p);
                   free(imp_name_off); free(exp_name_off); return 1; }
            int64_t pc = (int64_t)(text_va + r->off);
            int64_t delta = (int64_t)target - pc;
            uint32_t hi; int32_t lo;
            rv64_pcrel_hi_lo(delta, &hi, &lo);
            rv64put32(text + r->off, rv64_enc_u(hi, 5u, 0x17u));
            rv64put32(text + r->off + 4u, rv64_enc_i(lo, 5u, 0u, 1u, 0x67u));
            continue;
        }
        uint64_t target;
        bool gd = r->tls == 2;
        bool desc = r->tls == 3;
        bool imp = r->space == 3 && !gd && !desc;
        bool got_load = imp || (r->tls == 1 && r->space == 4);
        if (r->space == 0) target = text_va + r->target;
        else if (r->space == 1) target = data_va + r->target;
        else if (r->space == 2) target = const_va + r->target;
        else if (desc) target = got_va + got_desc_base + (uint64_t)r->tlsdesc_slot * 16u;
        else if (gd) target = got_va + got_gd_base + (uint64_t)r->tlsgd_slot * 16u;
        else if (r->space == 3) target = got_va + (uint64_t)r->target * 8u;
        else if (r->space == 4 && r->tls) target = got_va + (uint64_t)r->tls_slot * 8u;
        else { free(file); free(imports); free(exports); free(dynstr.p);
               free(tls_sym_slot); free(imp_name_off); free(exp_name_off); return 1; }
        int64_t pc = (int64_t)(text_va + r->off);
        int64_t delta = (int64_t)target - pc;
        uint32_t hi; int32_t lo;
        rv64_pcrel_hi_lo(delta, &hi, &lo);
        if (r->lo_off + 4u > code_size) {
            free(file); free(imports); free(exports); free(dynstr.p);
            free(imp_name_off); free(exp_name_off); return 1;
        }
        uint32_t rd = r->reg & 31u;
        uint32_t lo_word = rv64rd32(text + r->lo_off);
        uint32_t lo_rd = (lo_word >> 7) & 31u;
        uint32_t lo_op = lo_word & 0x7fu;
        rv64put32(text + r->off, rv64_enc_u(hi, rd, 0x17u));
        if (got_load) {
            if (lo_op == 0x03u || lo_op == 0x07u || lo_op == 0x67u) {
                rv64put32(text + r->lo_off,
                          (lo_word & ~(0xfffu << 20)) | (((uint32_t)lo & 0xfffu) << 20));
            } else {
                rv64put32(text + r->lo_off, rv64_enc_i(lo, rd, 3u, lo_rd ? lo_rd : rd, 0x03u));
            }
        } else if (r->got) {
            rv64put32(text + r->lo_off,
                      rv64_enc_i(lo, rd, 0u, lo_rd ? lo_rd : rd, 0x13u));
        } else if (lo_op == 0x23u) {
            uint32_t w = lo_word & ~((0x7fu << 25) | (0x1fu << 7));
            uint32_t u = (uint32_t)lo & 0xfffu;
            w |= ((u >> 5) & 0x7fu) << 25;
            w |= (u & 0x1fu) << 7;
            rv64put32(text + r->lo_off, w);
        } else if (lo_op == 0x13u || lo_op == 0x03u || lo_op == 0x07u ||
                   lo_op == 0x67u || lo_op == 0x1bu) {
            rv64put32(text + r->lo_off,
                      (lo_word & ~(0xfffu << 20)) | (((uint32_t)lo & 0xfffu) << 20));
        } else {
            rv64put32(text + r->lo_off,
                      rv64_enc_i(lo, rd, 0u, lo_rd ? lo_rd : rd, 0x13u));
        }
        if (desc) {
            if (r->add_off + 4u > code_size) {
                free(file); free(imports); free(exports); free(dynstr.p);
                free(tls_sym_slot); free(imp_name_off); free(exp_name_off); return 1;
            }
            uint32_t aw = rv64rd32(text + r->add_off);
            rv64put32(text + r->add_off,
                      (aw & ~(0xfffu << 20)) | (((uint32_t)lo & 0xfffu) << 20));
        }
    }

    /* Startup stub: run global initializer cores, then follow either the
     * Linux __libc_start_main path or the BSD crt startup ABI. */
    if (!shared) {
        uint32_t ew = 0, words[128];
        for (unsigned i = 0; i < 128; i++) words[i] = 0x00100073u; /* ebreak */
        const unsigned sp = 2, ra = 1, t0 = 5, t1 = 6, t2 = 7;
        const unsigned a0 = 10, a1 = 11, a2 = 12, a3 = 13, a4 = 14, a5 = 15, a6 = 16;
        const unsigned s1 = 9, s2 = 18, s3 = 19, s4 = 20, s5 = 21;
        #define RV_EMIT(ins_) (words[ew++] = (ins_))
        #define RV_MV(d_, s_) RV_EMIT(rv64_enc_i(0, (s_), 0u, (d_), 0x13u))
        #define RV_ADDI(d_, s_, imm_) RV_EMIT(rv64_enc_i((imm_), (s_), 0u, (d_), 0x13u))
        #define RV_LD(d_, b_, imm_) RV_EMIT(rv64_enc_i((imm_), (b_), 3u, (d_), 0x03u))
        #define RV_LW(d_, b_, imm_) RV_EMIT(rv64_enc_i((imm_), (b_), 2u, (d_), 0x03u))
        #define RV_SD(r_, b_, imm_) RV_EMIT(rv64_enc_s((imm_), (r_), (b_), 3u, 0x23u))
        #define RV_SLLI(d_, s_, sh_) RV_EMIT(rv64_enc_i((sh_), (s_), 1u, (d_), 0x13u))
        #define RV_ADD(d_, x_, y_) RV_EMIT(rv64_enc_r(0u, (y_), (x_), 0u, (d_), 0x33u))
        #define RV_BEQ(r_, off_) RV_EMIT(rv64_enc_b((off_), 0u, (r_), 0u))
        #define RV_CALL(tgt_) do { \
            int64_t _d = (int64_t)(uint64_t)(tgt_) - (int64_t)(entry_va + ew * 4u); \
            uint32_t _hi; int32_t _lo; \
            rv64_pcrel_hi_lo(_d, &_hi, &_lo); \
            RV_EMIT(rv64_enc_u(_hi, t0, 0x17u)); \
            RV_EMIT(rv64_enc_i(_lo, t0, 0u, ra, 0x67u)); \
        } while (0)
        #define RV_LOAD(rd_, val_) do { \
            int64_t _d = (int64_t)(uint64_t)(val_) - (int64_t)(entry_va + ew * 4u); \
            uint32_t _hi; int32_t _lo; \
            rv64_pcrel_hi_lo(_d, &_hi, &_lo); \
            RV_EMIT(rv64_enc_u(_hi, (rd_), 0x17u)); \
            RV_EMIT(rv64_enc_i(_lo, (rd_), 0u, (rd_), 0x13u)); \
        } while (0)

        int start_idx = -1, exit_idx = -1, atexit_idx = -1;
        const char *entry_import = freebsd_entry ? "__libc_start1" :
                                   netbsd_entry ? "_libc_init" :
                                   openbsd_entry ? "_csu_finish" :
                                   "__libc_start_main";
        for (uint32_t i = 0; i < nimports; i++) {
            if (!strcmp(imports[i].name, entry_import)) start_idx = (int)i;
            if (!strcmp(imports[i].name, "exit")) exit_idx = (int)i;
            if (!strcmp(imports[i].name, "atexit")) atexit_idx = (int)i;
        }
        uint64_t main_va = text_va + agg->main_off;

        /* Capture ABI entry arguments in callee-saved registers before any
         * initializer call. */
        if (freebsd_entry) {
            /* FreeBSD riscv entry: a0 = ap (argc/argv vector), a2 = cleanup.
             * __libc_start1(argc, argv, envp, cleanup, main). */
            RV_MV(s1, a0);
            RV_MV(s2, a2);
            RV_LD(s3, s1, 0);             /* argc */
            RV_ADDI(s4, s1, 8);           /* argv */
            RV_SLLI(t0, s3, 3);
            RV_ADD(t0, s4, t0);
            RV_ADDI(s5, t0, 8);           /* envp */
        } else if (netbsd_entry) {
            /* NetBSD riscv entry: a0 = cleanup, a1 = ps_strings. */
            RV_MV(s1, a0);
            RV_MV(s2, a1);
        } else if (openbsd_entry) {
            /* OpenBSD riscv entry: sp = argc/argv/envp, a3 = cleanup. */
            RV_LD(s2, sp, 0);             /* argc */
            RV_ADDI(s3, sp, 8);           /* argv */
            RV_SLLI(t0, s2, 3);
            RV_ADD(t0, s3, t0);
            RV_ADDI(s4, t0, 8);           /* envp */
            RV_MV(s1, a3);
        } else {
            /* Linux: a0 carries the rtld finalizer hook passed as a5 to
             * __libc_start_main; the stack holds argc/argv. */
            RV_MV(s1, a0);
            RV_MV(s2, sp);
        }
        RV_ADDI(sp, sp, -16);
        RV_EMIT(rv64_enc_i(-16, sp, 7u, sp, 0x13u)); /* andi sp,sp,-16 */
        for (uint32_t ii = 0; ii < agg->ninits; ii++)
            RV_CALL(text_va + agg->inits[ii]);

        if (freebsd_entry) {
            RV_MV(a0, s3);
            RV_MV(a1, s4);
            RV_MV(a2, s5);
            RV_MV(a3, s2);
            RV_LOAD(a4, main_va);
            RV_CALL(stubs_va + (uint64_t)start_idx * 12u);
        } else if (netbsd_entry) {
            RV_LD(s3, s2, 0);             /* argv */
            RV_LW(s4, s2, 8);             /* argc */
            RV_LD(s5, s2, 16);            /* envp */
            RV_LOAD(t0, exvars_va);
            RV_SD(s5, t0, 0);             /* environ */
            RV_SD(s2, t0, 16);            /* __ps_strings */
            RV_LOAD(t1, base + dynstr_off); /* default __progname = "" */
            RV_LD(t2, s3, 0);
            RV_BEQ(t2, 8);
            RV_MV(t1, t2);
            RV_SD(t1, t0, 8);             /* __progname */
            RV_CALL(stubs_va + (uint64_t)start_idx * 12u); /* _libc_init */
            RV_MV(a0, s1);
            RV_BEQ(s1, 8);
            RV_CALL(stubs_va + (uint64_t)atexit_idx * 12u);
            RV_MV(a0, s4);
            RV_MV(a1, s3);
            RV_MV(a2, s5);
            RV_CALL(main_va);
            RV_CALL(stubs_va + (uint64_t)exit_idx * 12u);
        } else if (openbsd_entry) {
            RV_MV(a0, s3);                /* argv */
            RV_MV(a1, s4);                /* envp */
            RV_MV(a2, s1);                /* cleanup */
            RV_CALL(stubs_va + (uint64_t)start_idx * 12u); /* _csu_finish */
            RV_LD(a2, a0, 0);             /* *environp */
            RV_MV(a0, s2);                /* argc */
            RV_MV(a1, s3);                /* argv */
            RV_CALL(main_va);
            RV_CALL(stubs_va + (uint64_t)exit_idx * 12u);
        } else {
            RV_LD(a1, s2, 0);             /* argc */
            RV_ADDI(a2, s2, 8);           /* argv */
            RV_LOAD(a0, main_va);
            RV_ADDI(a3, 0, 0);            /* init = NULL */
            RV_ADDI(a4, 0, 0);            /* fini = NULL */
            RV_MV(a5, s1);                /* rtld_fini */
            RV_EMIT(rv64_enc_i(-16, s2, 7u, a6, 0x13u)); /* stack_end */
            RV_CALL(stubs_va + (uint64_t)start_idx * 12u);
        }
        RV_EMIT(0x00100073u);             /* ebreak */
        #undef RV_EMIT
        #undef RV_MV
        #undef RV_ADDI
        #undef RV_LD
        #undef RV_LW
        #undef RV_SD
        #undef RV_SLLI
        #undef RV_ADD
        #undef RV_BEQ
        #undef RV_CALL
        #undef RV_LOAD
        if (ew * 4u > entry_size) {
            fprintf(stderr, "cfabric: RV64 entry stub overflow\n");
            free(file); free(imports); free(exports); free(dynstr.p);
            free(imp_name_off); free(exp_name_off);
            free(tls_sym_slot); free(local_tls_name_off);
            free(agg_dynsym); free(local_tls_syms);
            return 1;
        }
        for (unsigned i = 0; i < ew; i++)
            rv64put32(text + entry_rel + i * 4u, words[i]);
    }

    /* Pointer initializers: fixed addresses in ET_EXEC, RELATIVE relocations in ET_DYN. */
    for (uint32_t i = 0; i < agg->nptr; i++) {
        Rv64Ptr *p = &agg->ptr[i];
        uint32_t width = p->width ? p->width : 8u;
        if (p->off + width > data_size) continue;
        uint64_t target;
        if (p->space == 0) target = text_va + p->target;
        else if (p->space == 1) target = data_va + p->target;
        else if (p->space == 2) target = const_va + p->target;
        else target = 0;
        if (shared) {
            memset(file + data_off_file + data_rel + p->off, 0, width);
        } else {
            uint64_t val = target + (uint64_t)p->addend;
            if (width == 4) rv64put32(file + data_off_file + data_rel + p->off, (uint32_t)val);
            else rv64put64(file + data_off_file + data_rel + p->off, val);
        }
    }

    /* Dynamic symbol table. */
    for (uint32_t i = 0; i < nimports; i++) {
        uint8_t *se = file + dynsym_off + (1u + i) * 24u;
        rv64put32(se + 0, imp_name_off[i]);
        se[4] = (imports[i].tls_ie || imports[i].tls_gd || imports[i].tls_desc) ? 0x16 : 0x10; /* STT_TLS or STT_NOTYPE */
        rv64put16(se + 6, 0);
    }
    for (uint32_t i = 0; i < nexports; i++) {
        uint8_t *se = file + dynsym_off + (1u + nimports + i) * 24u;
        rv64put32(se + 0, exp_name_off[i]);
        if (exports[i].is_tls) {
            se[4] = 0x16; /* STB_GLOBAL | STT_TLS */
            se[5] = agg->sym[exports[i].sym].other;
            rv64put16(se + 6, 1);
            uint64_t value = exports[i].is_tbss ? (uint64_t)tls_tbss_base + exports[i].offset
                                                : exports[i].offset;
            rv64put64(se + 8, value);
            rv64put64(se + 16, exports[i].size);
        } else {
            se[4] = (uint8_t)(0x10 | (exports[i].is_code ? 2 : 1));
            rv64put16(se + 6, 1);
            uint64_t value = (exports[i].is_code ? text_va : data_va) + exports[i].offset;
            rv64put64(se + 8, value);
            rv64put64(se + 16, 0);
        }
    }
    for (uint32_t i = 0; i < nvars; i++) {
        uint8_t *se = file + dynsym_off + (1u + nimports + nexports + i) * 24u;
        rv64put32(se + 0, var_name_off[i]);
        se[4] = 0x11; /* STB_GLOBAL | STT_OBJECT */
        rv64put16(se + 6, 1);
        rv64put64(se + 8, exvars_va + (uint64_t)i * 8u);
        rv64put64(se + 16, 8);
    }
    for (uint32_t i = 0; i < ntls_locals; i++) {
        Rv64Sym *sym = &agg->sym[local_tls_syms[i]];
        uint8_t *se = file + dynsym_off + (tls_local_base + i) * 24u;
        rv64put32(se + 0, local_tls_name_off[i]);
        se[4] = 0x06; /* STB_LOCAL | STT_TLS */
        rv64put16(se + 6, 1);
        uint64_t value = sym->is_tbss ? (uint64_t)tls_tbss_base + sym->offset : sym->offset;
        rv64put64(se + 8, value);
        rv64put64(se + 16, sym->size);
    }
    uint32_t *buckets = calloc(nbucket, 4), *chains = calloc(nsyms, 4);
    if (!buckets || !chains) cf_die(0, "out of memory");
    for (uint32_t idx = 1; idx <= nglobal_syms; idx++) {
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
    rv64put32(file + hash_off, nbucket);
    rv64put32(file + hash_off + 4, nsyms);
    for (uint32_t i = 0; i < nbucket; i++)
        rv64put32(file + hash_off + 8 + i * 4, buckets[i]);
    for (uint32_t i = 0; i < nsyms; i++)
        rv64put32(file + hash_off + 8 + nbucket * 4 + i * 4, chains[i]);
    free(buckets); free(chains);

    /* Dynamic relocations: GOT slots for imports, RELATIVE for shared pointers. */
    uint32_t ridx = 0;
    for (uint32_t i = 0; i < nimports; i++) {
        if (openbsd_exe && imports[i].tls_ie) continue;
        if ((imports[i].tls_gd || imports[i].tls_desc) && !imports[i].tls_ie) continue;
        uint8_t *re = file + rela_off + ridx * 24u;
        rv64put64(re + 0, got_va + (uint64_t)i * 8u);
        rv64put64(re + 8, ((uint64_t)(i + 1) << 32) |
                         (imports[i].tls_ie ? 11u : 2u)); /* TLS_TPREL64 or R_RISCV_64 */
        rv64put64(re + 16, 0);
        ridx++;
    }
    for (uint32_t si = 0; si < agg->nsym; si++) {
        if (tls_sym_slot[si] == UINT32_MAX) continue;
        if (openbsd_exe) {
            Rv64Sym *sym = &agg->sym[si];
            uint64_t val = sym->is_tbss ? (uint64_t)tls_tbss_base + sym->offset : sym->offset;
            /* OpenBSD variant-1 executable TLS begins 16 bytes after TP. */
            rv64put64(file + data_off_file + (uint64_t)tls_sym_slot[si] * 8u, val + 16u);
            continue;
        }
        uint8_t *re = file + rela_off + ridx * 24u;
        rv64put64(re + 0, got_va + (uint64_t)tls_sym_slot[si] * 8u);
        rv64put64(re + 8, ((uint64_t)agg_dynsym[si] << 32) | 11u); /* R_RISCV_TLS_TPREL64 */
        rv64put64(re + 16, 0);
        ridx++;
    }
    for (uint32_t k = 0; k < agg->nref; k++) {
        Rv64Ref *r = &agg->refs[k];
        if (r->tls != 2 || !r->tls_leader) continue;
        uint32_t symidx = r->space == 3 ? 1u + r->target : agg_dynsym[r->target];
        uint64_t pair = got_va + got_gd_base + (uint64_t)r->tlsgd_slot * 16u;
        uint8_t *re = file + rela_off + ridx * 24u;
        rv64put64(re + 0, pair);
        rv64put64(re + 8, ((uint64_t)symidx << 32) | 7u); /* TLS_DTPMOD64 */
        rv64put64(re + 16, 0);
        ridx++;
        re = file + rela_off + ridx * 24u;
        rv64put64(re + 0, pair + 8u);
        rv64put64(re + 8, ((uint64_t)symidx << 32) | 9u); /* TLS_DTPREL64 */
        rv64put64(re + 16, 0);
        ridx++;
    }
    for (uint32_t k = 0; k < agg->nref; k++) {
        Rv64Ref *r = &agg->refs[k];
        if (r->tls != 3 || !r->tls_leader) continue;
        uint32_t symidx = r->space == 3 ? 1u + r->target : agg_dynsym[r->target];
        uint64_t desc = got_va + got_desc_base + (uint64_t)r->tlsdesc_slot * 16u;
        uint8_t *re = file + rela_off + ridx * 24u;
        rv64put64(re + 0, desc);
        rv64put64(re + 8, ((uint64_t)symidx << 32) | 12u); /* R_RISCV_TLSDESC */
        rv64put64(re + 16, 0);
        ridx++;
    }
    if (shared) {
        for (uint32_t i = 0; i < agg->nptr; i++) {
            Rv64Ptr *p = &agg->ptr[i];
            uint64_t target;
            if (p->space == 0) target = text_va + p->target;
            else if (p->space == 1) target = data_va + p->target;
            else if (p->space == 2) target = const_va + p->target;
            else target = 0;
            uint8_t *re = file + rela_off + ridx * 24u;
            rv64put64(re + 0, data_va + p->off);
            rv64put64(re + 8, 3u); /* R_RISCV_RELATIVE */
            rv64put64(re + 16, target + (uint64_t)p->addend);
            ridx++;
        }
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
    if (shared && needs_static_tls) { dv[di][0] = 30; dv[di++][1] = 0x10; }
    dv[di][0] = 0; dv[di++][1] = 0;
    for (unsigned i = 0; i < di; i++) {
        rv64put64(dyn + i * 16, dv[i][0]);
        rv64put64(dyn + i * 16 + 8, dv[i][1]);
    }

    /* Program headers and ELF header. */
    if (shared) {
        rv64_phdr(file + 64 + 0 * 56, 1, 5, 0, base, rx_end, rx_end, page);
        rv64_phdr(file + 64 + 1 * 56, 1, 6, data_off_file, rw_va, rw_file_size,
                  rw_memsz, page);
        rv64_phdr(file + 64 + 2 * 56, 2, 6, data_off_file + dynamic_rel, dynamic_va,
                  dynamic_size, dynamic_size, 8);
        rv64_phdr(file + 64 + 3 * 56, 0x6474e551u, 6, 0, 0, 0, 0, 16);
        if (has_tls_block)
            rv64_phdr(file + 64 + 4 * 56, 7, 4, data_off_file + tls_rel, tls_va,
                      agg->tdata_len, tls_memsz, tls_align);
    } else {
        unsigned pi = 0;
        if (openbsd_entry)
            rv64_phdr(file + 64 + pi++ * 56, 6, 4, 64, base + 64,
                      (uint64_t)phnum * 56u, (uint64_t)phnum * 56u, 8);
        rv64_phdr(file + 64 + pi++ * 56, 3, 4, interp_off, base + interp_off,
                  interp_size, interp_size, 1);
        rv64_phdr(file + 64 + pi++ * 56, 1, 5, 0, base, rx_end, rx_end, page);
        rv64_phdr(file + 64 + pi++ * 56, 1, 6, data_off_file, rw_va, rw_file_size,
                  rw_memsz, page);
        rv64_phdr(file + 64 + pi++ * 56, 2, 6, data_off_file + dynamic_rel, dynamic_va,
                  dynamic_size, dynamic_size, 8);
        rv64_phdr(file + 64 + pi++ * 56, 0x6474e551u, 6, 0, 0, 0, 0, 16);
        if (has_tls_block)
            rv64_phdr(file + 64 + pi++ * 56, 7, 4, data_off_file + tls_rel, tls_va,
                      agg->tdata_len, tls_memsz, tls_align);
        if (openbsd_entry)
            rv64_phdr(file + 64 + pi++ * 56, 4, 4, note_off, base + note_off,
                      note_size, note_size, 4);
    }
    static const uint8_t ident[16] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0};
    memcpy(file, ident, 16);
    file[7] = cf_elf_osabi_byte();
    rv64put16(file + 16, shared ? 3 : 2);
    rv64put16(file + 18, 243); /* EM_RISCV */
    rv64put32(file + 20, 1);
    rv64put64(file + 24, shared ? 0 : entry_va);
    rv64put64(file + 32, 64);
    rv64put64(file + 40, 0);
    rv64put32(file + 48, 4u | ((g_cf.cli_flags & CLI_DENSITY) ? 1u : 0u));
    rv64put16(file + 52, 64);
    rv64put16(file + 54, 56);
    rv64put16(file + 56, (uint16_t)phnum);
    rv64put16(file + 58, 0);
    rv64put16(file + 60, 0);
    rv64put16(file + 62, 0);
    if (dbg && !debug_split) {
        size_t length = (size_t)file_size;
        CfElfSectionInfo base_sec[8];
        unsigned nbase = 0;
        memset(base_sec, 0, sizeof(base_sec));
        base_sec[nbase++] = (CfElfSectionInfo){0};
        if (!shared)
            base_sec[nbase++] = (CfElfSectionInfo){
                ".interp", 1, 2, base + interp_off, interp_off, interp_size, 1, 0, 0, 0};
        base_sec[nbase++] = (CfElfSectionInfo){
            ".text", 1, 6, text_va, text_off_file, text_size, 16, 0, 0, 0};
        base_sec[nbase++] = (CfElfSectionInfo){
            ".rodata", 1, 2, const_va, const_off_file, const_size, 16, 0, 0, 0};
        base_sec[nbase++] = (CfElfSectionInfo){
            ".dynamic", 6, 3, dynamic_va, data_off_file + dynamic_rel, dynamic_size,
            8, 16, 0, 0};
        base_sec[nbase++] = (CfElfSectionInfo){
            ".got", 1, 3, got_va, data_off_file, got_size, 8, 0, 0, 0};
        base_sec[nbase++] = (CfElfSectionInfo){
            ".data", 1, 3, data_va, data_off_file + data_rel, data_size, 8, 0, 0, 0};
        uint64_t shoff = 0;
        uint16_t shnum = 0, shstr = 0;
        cf_dwarf_elf_append(dbg, &file, &length, base_sec, nbase, true, false,
                            &shoff, &shnum, &shstr);
        file_size = length;
        rv64put64(file + 40, shoff);
        rv64put16(file + 58, 64);
        rv64put16(file + 60, shnum);
        rv64put16(file + 62, shstr);
    }
    FILE *out = fopen(path, "wb");
    bool ok = out && fwrite(file, 1, (size_t)file_size, out) == (size_t)file_size &&
              fclose(out) == 0;
    if (ok && debug_split)
        ok = cf_dwarf_elf_companion(dpath, dbg, true, false, 243, shared ? 3 : 2,
                                    text_va, text_size) == 0;
    if (!ok) fprintf(stderr, "cfabric: cannot write '%s'\n", path);
    free(file); free(imports); free(exports); free(dynstr.p);
    free(imp_name_off); free(exp_name_off); free(tls_sym_slot);
    free(local_tls_name_off); free(agg_dynsym); free(local_tls_syms);
    return ok ? 0 : 1;
}

int cf_rv64_write_elf_executable(const char *path, const char *runtime) {
    Rv64Agg agg;
    memset(&agg, 0, sizeof(agg));
    if (rv64_snapshot(&agg)) { rv64_free_agg(&agg); return 1; }
    CfDwarf dbg;
    cf_dwarf_init(&dbg);
    bool debug = (g_cf.cli_flags & CLI_DEBUG) != 0;
    if (debug) cf_dwarf_build(&dbg, 0);
    if (runtime) cf_rt_core_compile_elf(runtime);
    int rc = runtime && rv64_snapshot(&agg) ? 1 :
             rv64_write_elf_image(&agg, path, false, NULL, debug ? &dbg : NULL);
    if (debug) cf_dwarf_free(&dbg);
    rv64_free_agg(&agg);
    return rc;
}

int cf_rv64_write_elf_shared(const char *path, const char *soname) {
    Rv64Agg agg;
    memset(&agg, 0, sizeof(agg));
    if (rv64_snapshot(&agg)) { rv64_free_agg(&agg); return 1; }
    CfDwarf dbg;
    cf_dwarf_init(&dbg);
    bool debug = (g_cf.cli_flags & CLI_DEBUG) != 0;
    if (debug) cf_dwarf_build(&dbg, 0);
    int rc = rv64_write_elf_image(&agg, path, true, soname, debug ? &dbg : NULL);
    if (debug) cf_dwarf_free(&dbg);
    rv64_free_agg(&agg);
    return rc;
}

/* --- Read CFabric-generated RV64 ELF relocatable objects -------------- */
typedef struct {
    uint8_t space;      /* 0 code, 1 data/bss, 2 rodata, 3 undefined, 4 ignored,
                         * 5 TLS tdata, 6 TLS tbss */
    uint8_t is_code, is_global, is_var, is_tls, is_tbss;
    uint32_t off, size;
    const char *name;
} Rv64ObjSym;

static uint16_t rv64rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rv64rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rv64rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static const char *rv64_obj_shname(const uint8_t *file, uint64_t shoff, uint16_t shentsize,
                                   uint32_t idx, uint32_t shstr_off, uint64_t shstr_size) {
    const uint8_t *sh = file + shoff + (uint64_t)idx * shentsize;
    uint32_t name = rv64rd32(sh);
    if (name >= shstr_size) return "";
    return (const char *)(file + shstr_off + name);
}

static int rv64_obj_resolve(const uint8_t *file, const uint8_t *symtab, uint32_t sym_count,
                            uint32_t str_off, uint32_t str_size, uint32_t symidx,
                            uint32_t shnum, const uint8_t *sec_kind, const uint32_t *sec_base,
                            int64_t *addend, uint8_t *space,
                            uint32_t *target, uint8_t *is_var, char **name_out) {
    if (symidx >= sym_count) {
        fprintf(stderr, "cfabric: bad RV64 relocation symbol index\n");
        return 1;
    }
    const uint8_t *se = symtab + (uint64_t)symidx * 24u;
    uint32_t st_name = rv64rd32(se + 0);
    uint8_t info = se[4];
    uint16_t shndx = rv64rd16(se + 6);
    uint64_t value = rv64rd64(se + 8);
    const char *name = st_name < str_size ? (const char *)(file + str_off + st_name) : "";
    *is_var = (info & 0xf) == 1;
    *name_out = NULL;
    if (shndx == 0) {
        *space = 3;
        *target = 0;
        *name_out = rv64strdup(name);
        return 0;
    }
    if (shndx >= shnum || !sec_kind[shndx] || sec_kind[shndx] == CF_OSEC_TLS) {
        fprintf(stderr, "cfabric: unsupported RV64 object section for symbol '%s'\n", name);
        return 1;
    }
    int kind = sec_kind[shndx];
    if (kind == CF_OSEC_TEXT) *space = 0;
    else if (kind == CF_OSEC_RO) *space = 2;
    else *space = 1;
    *target = sec_base[shndx] + (uint32_t)value + (uint32_t)*addend;
    *addend = 0;
    return 0;
}

static int rv64_load_elf_object(Rv64Agg *agg, const char *path) {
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
        rv64rd16(file + 16) != 1 || rv64rd16(file + 18) != 243) {
        fprintf(stderr, "cfabric: '%s' is not a RISC-V 64-bit ELF relocatable object\n", path);
        free(file);
        return 1;
    }
    uint64_t shoff = rv64rd64(file + 40);
    uint16_t shentsize = rv64rd16(file + 58), shnum = rv64rd16(file + 60);
    uint16_t shstrndx = rv64rd16(file + 62);
    if (!shoff || shentsize < 64 || shstrndx >= shnum ||
        shoff + (uint64_t)shnum * shentsize > fsize) {
        fprintf(stderr, "cfabric: malformed RV64 ELF object '%s'\n", path);
        free(file);
        return 1;
    }
    const uint8_t *shstr = file + shoff + (uint64_t)shstrndx * shentsize;
    uint32_t shstr_off = (uint32_t)rv64rd64(shstr + 24);
    uint64_t shstr_size = rv64rd64(shstr + 32);
    if ((uint64_t)shstr_off + shstr_size > fsize) {
        fprintf(stderr, "cfabric: malformed RV64 object string table '%s'\n", path);
        free(file);
        return 1;
    }
    #define RV64_SH(i_) (file + shoff + (uint64_t)(i_) * shentsize)
    int sym_sec = -1, str_sec = -1;
    uint8_t *sec_kind = calloc(shnum, 1);
    uint8_t *sec_tbss = calloc(shnum, 1);
    uint32_t *sec_base = calloc(shnum, sizeof(*sec_base));
    if (!sec_kind || !sec_tbss || !sec_base) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < shnum; i++) {
        uint32_t type = rv64rd32(RV64_SH(i) + 4);
        uint64_t flags = rv64rd64(RV64_SH(i) + 8);
        const char *name = rv64_obj_shname(file, shoff, shentsize, i, shstr_off, shstr_size);
        if (!strcmp(name, ".symtab")) sym_sec = (int)i;
        else if (!strcmp(name, ".strtab")) str_sec = (int)i;
        int kind = cf_object_section_class(name, type, flags);
        if (kind) {
            sec_kind[i] = (uint8_t)kind;
            if (kind == CF_OSEC_TLS) sec_tbss[i] = type == 8u ? 1 : 0;
        }
    }
    if (sym_sec < 0 || str_sec < 0) {
        fprintf(stderr, "cfabric: '%s' has no .symtab/.strtab sections\n", path);
        free(sec_kind); free(sec_tbss); free(sec_base); free(file); return 1;
    }
    uint8_t zeros[16] = {0};
    for (uint32_t i = 1; i < shnum; i++) {
        uint64_t off64 = rv64rd64(RV64_SH(i) + 24);
        uint64_t size64 = rv64rd64(RV64_SH(i) + 32);
        uint64_t align = rv64rd64(RV64_SH(i) + 48);
        if (!sec_kind[i]) continue;
        if (size64 > UINT32_MAX || off64 + size64 > fsize) {
            fprintf(stderr, "cfabric: truncated RV64 ELF object '%s'\n", path);
            free(sec_kind); free(sec_tbss); free(sec_base); free(file); return 1;
        }
        if (align > 1) {
            if (align > 4096 || (align & (align - 1))) align = 16;
        } else align = 1;
        uint32_t size = (uint32_t)size64;
        uint8_t kind = sec_kind[i];
        if (kind == CF_OSEC_TEXT) {
            uint32_t at = rv64align(agg->code_len, (uint32_t)align);
            if (at > agg->code_len)
                rv64append(&agg->code, &agg->code_len, &agg->code_cap, zeros, at - agg->code_len);
            sec_base[i] = agg->code_len;
            if (size) rv64append(&agg->code, &agg->code_len, &agg->code_cap,
                                 file + (size_t)off64, size);
        } else if (kind == CF_OSEC_RO) {
            uint32_t at = rv64align(agg->str_len, (uint32_t)align);
            if (at > agg->str_len)
                rv64append(&agg->str, &agg->str_len, &agg->str_cap, zeros, at - agg->str_len);
            sec_base[i] = agg->str_len;
            if (size) rv64append(&agg->str, &agg->str_len, &agg->str_cap,
                                 file + (size_t)off64, size);
        } else if (kind == CF_OSEC_DATA || kind == CF_OSEC_BSS) {
            uint32_t at = rv64align(agg->data_len, (uint32_t)align);
            if (at > agg->data_len)
                rv64append(&agg->data, &agg->data_len, &agg->data_cap, zeros, at - agg->data_len);
            sec_base[i] = agg->data_len;
            if (kind == CF_OSEC_DATA && size)
                rv64append(&agg->data, &agg->data_len, &agg->data_cap,
                           file + (size_t)off64, size);
            else if (size) {
                for (uint32_t left = size; left > 0; ) {
                    uint32_t n = left > 16u ? 16u : left;
                    rv64append(&agg->data, &agg->data_len, &agg->data_cap, zeros, n);
                    left -= n;
                }
            }
        } else if (kind == CF_OSEC_TLS) {
            uint32_t talign = (align <= 1 || align > 4096 || (align & (align - 1))) ? 1 : (uint32_t)align;
            if (talign > agg->tls_align) agg->tls_align = talign;
            if (sec_tbss[i]) {
                uint32_t at = rv64align(agg->tbss_size, talign);
                sec_base[i] = at;
                agg->tbss_size = at + size;
            } else {
                uint32_t at = rv64align(agg->tdata_len, talign);
                while (agg->tdata_len < at) {
                    uint32_t n = at - agg->tdata_len > 16 ? 16u : at - agg->tdata_len;
                    rv64append(&agg->tdata, &agg->tdata_len, &agg->tdata_cap, zeros, n);
                }
                sec_base[i] = agg->tdata_len;
                if (size) rv64append(&agg->tdata, &agg->tdata_len, &agg->tdata_cap,
                                     file + (size_t)off64, size);
            }
        } else {
            sec_base[i] = UINT32_MAX;
        }
    }
    uint32_t sym_off = (uint32_t)rv64rd64(RV64_SH(sym_sec) + 24);
    uint64_t sym_size64 = rv64rd64(RV64_SH(sym_sec) + 32);
    uint32_t str_off = (uint32_t)rv64rd64(RV64_SH(str_sec) + 24);
    uint64_t str_size64 = rv64rd64(RV64_SH(str_sec) + 32);
    if ((uint64_t)sym_off + sym_size64 > fsize || (uint64_t)str_off + str_size64 > fsize ||
        sym_size64 % 24u != 0 || str_size64 > UINT32_MAX) {
        fprintf(stderr, "cfabric: malformed RV64 symbol table in '%s'\n", path);
        free(sec_kind); free(sec_base); free(file);
        return 1;
    }
    uint32_t str_size = (uint32_t)str_size64;
    uint32_t sym_count = (uint32_t)(sym_size64 / 24u);
    const uint8_t *symtab = file + sym_off;
    Rv64ObjSym *objs = calloc(sym_count ? sym_count : 1, sizeof(*objs));
    uint32_t *sym_agg = malloc((sym_count ? sym_count : 1) * sizeof(*sym_agg));
    if (!objs || !sym_agg) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < sym_count; i++) sym_agg[i] = UINT32_MAX;
    for (uint32_t i = 0; i < sym_count; i++) {
        const uint8_t *se = symtab + (uint64_t)i * 24u;
        uint32_t st_name = rv64rd32(se + 0);
        uint8_t info = se[4];
        uint16_t shndx = rv64rd16(se + 6);
        uint64_t value = rv64rd64(se + 8);
        uint64_t st_size = rv64rd64(se + 16);
        int bind = info >> 4;
        int type = info & 0xf;
        const char *name = st_name < str_size ? (const char *)(file + str_off + st_name) : "";
        objs[i].name = name;
        objs[i].is_global = (bind == 1 || bind == 2);
        objs[i].is_var = (type == 1 || type == 6);
        objs[i].size = st_size > UINT32_MAX ? UINT32_MAX : (uint32_t)st_size;
        objs[i].space = 4;
        if (i == 0) continue;
        if (shndx == 0) {
            objs[i].space = 3;
        } else if (shndx < shnum && sec_kind[shndx]) {
            int kind = sec_kind[shndx];
            if (kind == CF_OSEC_TEXT) {
                objs[i].space = 0; objs[i].is_code = 1;
            } else if (kind == CF_OSEC_RO) {
                objs[i].space = 2;
            } else if (kind == CF_OSEC_TLS) {
                objs[i].is_tls = 1;
                objs[i].is_tbss = sec_tbss[shndx];
                objs[i].space = sec_tbss[shndx] ? 6 : 5;
            } else {
                objs[i].space = 1;
            }
            objs[i].off = sec_base[shndx] + (uint32_t)value;
            if (objs[i].is_tls && type != 3) {
                Rv64Sym s;
                memset(&s, 0, sizeof(s));
                if (objs[i].is_global && name[0]) s.name = rv64strdup(name);
                else {
                    char local[64];
                    snprintf(local, sizeof(local), "cf.local.tls.%u.%u", agg->nsym, i);
                    s.name = rv64strdup(local);
                }
                s.is_static = (objs[i].is_global && name[0]) ? 0 : 1;
                s.is_export = (objs[i].is_global && name[0] &&
                               !strstr(name, "__cf_") && strncmp(name, "cf.", 3) &&
                               strncmp(name, ".L", 2)) ? 1 : 0;
                s.is_tls = 1;
                s.other = se[5] & 3;
                if (s.other == STV_HIDDEN || s.other == STV_INTERNAL) s.is_export = 0;
                s.is_tbss = objs[i].is_tbss;
                s.offset = objs[i].off;
                s.size = objs[i].size;
                sym_agg[i] = agg->nsym;
                agg->sym = rv64grow(agg->sym, &agg->sym_cap, agg->nsym + 1, sizeof(*agg->sym));
                agg->sym[agg->nsym++] = s;
            } else if ((objs[i].space == 0 || objs[i].space == 1) && objs[i].is_global &&
                type != 3 && name[0]) {
                Rv64Sym s;
                memset(&s, 0, sizeof(s));
                s.name = rv64strdup(name);
                s.is_code = objs[i].is_code;
                s.is_static = 0;
                s.is_export = (!strstr(name, "__cf_") && strncmp(name, "cf.", 3) &&
                               strncmp(name, ".L", 2)) ? 1 : 0;
                s.offset = objs[i].off;
                agg->sym = rv64grow(agg->sym, &agg->sym_cap, agg->nsym + 1, sizeof(*agg->sym));
                agg->sym[agg->nsym++] = s;
                if (objs[i].is_code && !strcmp(name, "main")) {
                    agg->main_off = objs[i].off;
                    agg->has_main = true;
                }
            }
        }
    }
    for (uint32_t rs = 0; rs < shnum; rs++) {
        if (rv64rd32(RV64_SH(rs) + 4) != 4u) continue;
        uint32_t tgt = rv64rd32(RV64_SH(rs) + 44);
        if (tgt >= shnum || !sec_kind[tgt]) continue;
        uint8_t tk = sec_kind[tgt];
        if (tk == CF_OSEC_TLS && rv64rd64(RV64_SH(rs) + 32)) {
            fprintf(stderr, "cfabric: unsupported relocation in RV64 TLS template in '%s'\n", path);
            free(sec_kind); free(sec_tbss); free(sec_base); free(objs); free(sym_agg); free(file);
            return 1;
        }
        if (tk != CF_OSEC_TEXT && tk != CF_OSEC_DATA && tk != CF_OSEC_BSS) continue;
        uint64_t roff64 = rv64rd64(RV64_SH(rs) + 24);
        uint64_t rsize64 = rv64rd64(RV64_SH(rs) + 32);
        if (roff64 + rsize64 > fsize || rsize64 > UINT32_MAX) {
            fprintf(stderr, "cfabric: malformed RV64 relocations in '%s'\n", path);
            free(objs); free(sec_kind); free(sec_base); free(file); return 1;
        }
        uint32_t roff = (uint32_t)roff64, rsize = (uint32_t)rsize64;
        uint32_t tbase = sec_base[tgt];
        if (tk == CF_OSEC_TEXT) {
            uint32_t ref_start = agg->nref;
            /* Pass 1: high-part address loads and direct calls. */
            for (uint32_t off = 0; off + 24 <= rsize; off += 24) {
                const uint8_t *re = file + roff + off;
                uint64_t r_offset = rv64rd64(re + 0);
                uint64_t r_info = rv64rd64(re + 8);
                int64_t r_addend = (int64_t)rv64rd64(re + 16);
                uint32_t symidx = (uint32_t)(r_info >> 32);
                uint32_t type = (uint32_t)r_info;
                if (type == 51u || type == 24u || type == 25u ||
                    type == 63u || type == 64u || type == 65u) continue;
                if (type != 20u && type != 23u && type != 18u && type != 19u &&
                    type != 21u && type != 22u && type != 62u) {
                    fprintf(stderr, "cfabric: unsupported RV64 text relocation type %u in '%s'\n",
                            type, path);
                    free(objs); free(sec_kind); free(sec_tbss); free(sec_base); free(sym_agg); free(file); return 1;
                }
                if (r_offset + 8 > rv64rd64(RV64_SH(tgt) + 32)) {
                    fprintf(stderr, "cfabric: RV64 text relocation out of range in '%s'\n", path);
                    free(objs); free(sec_kind); free(sec_tbss); free(sec_base); free(sym_agg); free(file); return 1;
                }
                uint8_t space = 0, is_var = 0;
                uint32_t target = 0;
                char *name = NULL;
                bool tls_rel = type == 21u || type == 22u || type == 62u;
                if (type == 62u && g_cf.target_os == CF_OS_OPENBSD) {
                    fprintf(stderr, "cfabric: TLSDESC is not supported for OpenBSD ('%s')\n", path);
                    free(objs); free(sec_kind); free(sec_tbss); free(sec_base); free(sym_agg); free(file); return 1;
                }
                if (tls_rel) {
                    if (symidx >= sym_count) {
                        fprintf(stderr, "cfabric: bad RV64 TLS relocation symbol in '%s'\n", path);
                        free(objs); free(sec_kind); free(sec_tbss); free(sec_base); free(sym_agg); free(file); return 1;
                    }
                    const uint8_t *tse = symtab + (uint64_t)symidx * 24u;
                    uint16_t tsh = rv64rd16(tse + 6);
                    uint32_t stn = rv64rd32(tse + 0);
                    const char *tnm = stn < str_size ? (const char *)(file + str_off + stn) : "";
                    if (tsh == 0) {
                        space = 3;
                        target = 0;
                        name = rv64strdup(tnm);
                        is_var = 1;
                    } else if (tsh < shnum && sec_kind[tsh] == CF_OSEC_TLS &&
                               sym_agg[symidx] != UINT32_MAX) {
                        space = 4;
                        target = sym_agg[symidx];
                    } else {
                        fprintf(stderr, "cfabric: unsupported RV64 TLS relocation symbol '%s' in '%s'\n",
                                tnm, path);
                        free(objs); free(sec_kind); free(sec_tbss); free(sec_base); free(sym_agg); free(file); return 1;
                    }
                } else if (rv64_obj_resolve(file, symtab, sym_count, str_off, str_size, symidx,
                                     shnum, sec_kind, sec_base, &r_addend,
                                     &space, &target, &is_var, &name)) {
                    free(name); free(objs); free(sec_kind); free(sec_tbss); free(sec_base); free(sym_agg); free(file); return 1;
                }
                if (space == 3 && r_addend != 0) {
                    fprintf(stderr, "cfabric: non-zero addend on RV64 external '%s' is unsupported\n",
                            name ? name : "");
                    free(name); free(objs); free(sec_kind); free(sec_base); free(file); return 1;
                }
                uint32_t word = rv64rd32(agg->code + (size_t)tbase + (size_t)r_offset);
                Rv64Ref rec;
                memset(&rec, 0, sizeof(rec));
                rec.off = tbase + (uint32_t)r_offset;
                rec.lo_off = rec.off + 4u;
                rec.space = space;
                rec.target = target;
                rec.got = (uint8_t)(type != 22u && type != 62u &&
                                    (space == 3 || type == 20u || tls_rel));
                rec.call = (uint8_t)(type == 18u || type == 19u);
                rec.tls = (uint8_t)(tls_rel ? (type == 22u ? 2 : (type == 62u ? 3 : 1)) : 0);
                rec.is_var = is_var;
                rec.name = name;
                rec.reg = rec.call ? 0u : (uint8_t)((word >> 7) & 31u);
                if (!rec.call && (word & 0x7fu) != 0x17u) {
                    fprintf(stderr, "cfabric: RV64 relocation is not on an auipc in '%s'\n", path);
                    free(name); free(objs); free(sec_kind); free(sec_base); free(file); return 1;
                }
                agg->refs = rv64grow(agg->refs, &agg->ref_cap, agg->nref + 1, sizeof(*agg->refs));
                agg->refs[agg->nref++] = rec;
            }
            /* Pass 2: attach LO12 instructions (they may not be adjacent). */
            for (uint32_t off = 0; off + 24 <= rsize; off += 24) {
                const uint8_t *re = file + roff + off;
                uint64_t r_offset = rv64rd64(re + 0);
                uint64_t r_info = rv64rd64(re + 8);
                uint32_t symidx = (uint32_t)(r_info >> 32);
                uint32_t type = (uint32_t)r_info;
                if (type != 24u && type != 25u && type != 63u &&
                    type != 64u && type != 65u) continue;
                if (symidx >= sym_count) {
                    fprintf(stderr, "cfabric: bad RV64 LO12 label in '%s'\n", path);
                    free(objs); free(sec_kind); free(sec_base); free(file); return 1;
                }
                const uint8_t *lse = symtab + (uint64_t)symidx * 24u;
                uint16_t lsh = rv64rd16(lse + 6);
                uint64_t lval = rv64rd64(lse + 8);
                if ((int)lsh != (int)tgt) {
                    fprintf(stderr, "cfabric: RV64 LO12 label in wrong section in '%s'\n", path);
                    free(objs); free(sec_kind); free(sec_base); free(file); return 1;
                }
                uint32_t hi_off = tbase + (uint32_t)lval;
                uint32_t insn_off = tbase + (uint32_t)r_offset;
                bool found = false;
                for (uint32_t k = ref_start; k < agg->nref; k++) {
                    if (agg->refs[k].off != hi_off || agg->refs[k].call) continue;
                    if (type == 63u || type == 64u || type == 65u) {
                        if (agg->refs[k].tls != 3) continue;
                        if (type == 63u) agg->refs[k].lo_off = insn_off;
                        else if (type == 64u) agg->refs[k].add_off = insn_off;
                        /* 65 is the TLSDESC_CALL marker on jalr; no patch. */
                    } else {
                        agg->refs[k].lo_off = insn_off;
                    }
                    found = true;
                    break;
                }
                if (!found) {
                    fprintf(stderr, "cfabric: unmatched RV64 LO12 relocation in '%s'\n", path);
                    free(objs); free(sec_kind); free(sec_base); free(file); return 1;
                }
            }
        } else {
            for (uint32_t off = 0; off + 24 <= rsize; off += 24) {
                const uint8_t *re = file + roff + off;
                uint64_t r_offset = rv64rd64(re + 0);
                uint64_t r_info = rv64rd64(re + 8);
                int64_t r_addend = (int64_t)rv64rd64(re + 16);
                uint32_t symidx = (uint32_t)(r_info >> 32);
                uint32_t type = (uint32_t)r_info;
                if (type == 51u) continue;
                if (type != 1u && type != 2u) {
                    fprintf(stderr, "cfabric: unsupported RV64 data relocation type %u in '%s'\n",
                            type, path);
                    free(objs); free(sec_kind); free(sec_base); free(file); return 1;
                }
                uint32_t width = type == 1u ? 4u : 8u;
                if (r_offset + width > rv64rd64(RV64_SH(tgt) + 32)) {
                    fprintf(stderr, "cfabric: RV64 data relocation out of range in '%s'\n", path);
                    free(objs); free(sec_kind); free(sec_base); free(file); return 1;
                }
                uint8_t space = 0, is_var = 0;
                uint32_t target = 0;
                char *name = NULL;
                if (rv64_obj_resolve(file, symtab, sym_count, str_off, str_size, symidx,
                                     shnum, sec_kind, sec_base, &r_addend,
                                     &space, &target, &is_var, &name)) {
                    free(name); free(objs); free(sec_kind); free(sec_base); free(file); return 1;
                }
                Rv64Ptr p;
                memset(&p, 0, sizeof(p));
                p.off = tbase + (uint32_t)r_offset;
                p.space = space;
                p.width = (uint8_t)width;
                p.target = target;
                p.addend = r_addend;
                p.is_var = is_var;
                p.name = name;
                agg->ptr = rv64grow(agg->ptr, &agg->ptr_cap, agg->nptr + 1, sizeof(*agg->ptr));
                agg->ptr[agg->nptr++] = p;
            }
        }
    }
    #undef RV64_SH
    free(objs);
    free(sym_agg);
    free(sec_kind);
    free(sec_tbss);
    free(sec_base);
    free(file);
    return 0;
}

static bool rv64_elf_object_cb(void *ctx, const char *path) {
    return rv64_load_elf_object(ctx, path) == 0;
}

static bool cf_link_path_is_cpp(const char *p) {
    static const char *exts[] = {".cc", ".cpp", ".cxx", ".c++", ".cp", ".C"};
    size_t n = strlen(p);
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        size_t m = strlen(exts[i]);
        if (n > m && !strcmp(p + n - m, exts[i])) return true;
    }
    return false;
}
static bool cf_link_path_is_c(const char *p) {
    size_t n = strlen(p);
    return n >= 2 && (!strcmp(p + n - 2, ".c") || !strcmp(p + n - 2, ".i"));
}

int cf_rv64_link_files(const char *const *paths, int count, const char *out_path,
                       bool shared) {
    if (count <= 0) cf_die(0, "--link requires at least one input file");
    Rv64Agg agg;
    memset(&agg, 0, sizeof(agg));
    CfDwarf dbg;
    cf_dwarf_init(&dbg);
    bool debug = (g_cf.cli_flags & CLI_DEBUG) != 0;
    uint32_t saved = g_cf.cli_flags;
    g_cf.cli_flags &= ~CLI_HOSTED_EXE;
    g_cf.cli_flags |= CLI_HOSTED_OBJ;
    if (shared) g_cf.cli_flags |= CLI_PIC | CLI_SHARED;
    for (int i = 0; i < count; i++) {
        size_t n = strlen(paths[i]);
        if (n >= 2 && (!strcmp(paths[i] + n - 2, ".o") || !strcmp(paths[i] + n - 2, ".a"))) {
            if (!strcmp(paths[i] + n - 2, ".a")) {
                if (!cf_object_load_archive(&agg, rv64_elf_object_cb, paths[i])) {
                    cf_dwarf_free(&dbg); rv64_free_agg(&agg); g_cf.cli_flags = saved;
                    return 1;
                }
            } else if (rv64_load_elf_object(&agg, paths[i])) {
                cf_dwarf_free(&dbg); rv64_free_agg(&agg); g_cf.cli_flags = saved;
                return 1;
            }
            continue;
        }
        if (!cf_link_path_is_c(paths[i]) && !cf_link_path_is_cpp(paths[i])) {
            fprintf(stderr, "cfabric: self-contained linking supports C sources, ELF objects or archives ('%s')\n",
                    paths[i]);
            cf_dwarf_free(&dbg); rv64_free_agg(&agg); g_cf.cli_flags = saved;
            return 1;
        }
        if (debug) cf_debug_begin(paths[i]);
        const char *src = cf_load_source(paths[i]);
        if (!src) {
            fprintf(stderr, "%s\n", g_cf.last_err);
            if (debug) cf_debug_end();
            cf_dwarf_free(&dbg); rv64_free_agg(&agg); g_cf.cli_flags = saved;
            return 1;
        }
        uint32_t code_base = agg.code_len;
        cf_frontend_compile(cf_link_path_is_cpp(paths[i]) ? CF_LANG_CPP : CF_LANG_C, src, paths[i]);
        if (rv64_snapshot(&agg)) {
            if (debug) cf_debug_end();
            cf_dwarf_free(&dbg); rv64_free_agg(&agg); g_cf.cli_flags = saved;
            return 1;
        }
        if (debug) {
            CfDwarf unit;
            cf_dwarf_build(&unit, code_base);
            cf_dwarf_merge(&dbg, &unit);
        }
        if (debug) cf_debug_end();
    }
    g_cf.cli_flags = saved;
    int rc = rv64_write_elf_image(&agg, out_path, shared, out_path, debug ? &dbg : NULL);
    if (debug) cf_dwarf_free(&dbg);
    rv64_free_agg(&agg);
    if (rc == 0) chmod(out_path, 0755);
    return rc;
}

typedef struct {
    const char *name;
    uint64_t    value;
    uint16_t    shndx;
    uint8_t     bind, type, other;
} RvOSym;

typedef struct {
    uint32_t off, sym, type;
    int64_t  addend;
} RvRela;

static int rv64_find_global(const Rv64Agg *agg, const char *name) {
    for (uint32_t i = 0; i < agg->nsym; i++)
        if (!agg->sym[i].is_static && !strcmp(agg->sym[i].name, name)) return (int)i;
    return -1;
}

static uint64_t rv64_resolve_def(const Rv64Agg *agg, uint32_t space, uint32_t target,
                                 const uint32_t *sym_idx, uint32_t *out_sym,
                                 int64_t *out_addend) {
    int best = -1;
    for (uint32_t i = 0; i < agg->nsym; i++) {
        bool code = (space == 0);
        if ((agg->sym[i].is_code != 0) != code) continue;
        if (agg->sym[i].offset > target) continue;
        if (best < 0 || agg->sym[i].offset > agg->sym[best].offset) best = (int)i;
    }
    if (best >= 0) {
        *out_sym = sym_idx[best];
        *out_addend += (int64_t)target - (int64_t)agg->sym[best].offset;
        return agg->sym[best].offset;
    }
    *out_sym = (space == 0) ? 1u : 3u; /* section symbols .text / .data */
    *out_addend += target;
    return 0;
}

int cf_rv64_write_elf_object(const char *path) {
    Rv64Agg agg;
    memset(&agg, 0, sizeof(agg));
    if (rv64_snapshot(&agg)) { rv64_free_agg(&agg); return 1; }
    bool debug = (g_cf.cli_flags & CLI_DEBUG) != 0;
    CfDwarf dw;
    cf_dwarf_init(&dw);
    if (debug) cf_dwarf_build(&dw, 0);
    uint32_t code_len = agg.code_len;
    uint8_t *code = malloc(code_len ? code_len : 1);
    uint8_t *data = malloc(agg.data_len ? agg.data_len : 1);
    uint8_t *tdata = malloc(agg.tdata_len ? agg.tdata_len : 1);
    if (!code || !data || !tdata) cf_die(0, "out of memory");
    if (code_len) memcpy(code, agg.code, code_len);
    if (agg.data_len) memcpy(data, agg.data, agg.data_len);
    if (agg.tdata_len) memcpy(tdata, agg.tdata, agg.tdata_len);

    const char *sec_names[4] = {".text", ".rodata", ".data", ".bss"};
    uint32_t maxsyms = 8 + DW_SECTIONS + agg.nsym + agg.nref * 2 + agg.nptr * 2;
    RvOSym *syms = calloc(maxsyms, sizeof(*syms));
    char **own_names = calloc(maxsyms, sizeof(*own_names));
    uint32_t *agg_sym_idx = calloc(agg.nsym ? agg.nsym : 1, sizeof(*agg_sym_idx));
    uint32_t *ref_lo_sym = calloc(agg.nref ? agg.nref : 1, sizeof(*ref_lo_sym));
    if (!syms || !own_names || !agg_sym_idx || !ref_lo_sym) cf_die(0, "out of memory");
    uint32_t nsym = 1; /* null */
    /* Section symbols are local: .text=1 .rodata=2 .data=3 .bss=4. */
    for (uint32_t i = 0; i < 4; i++) {
        syms[nsym].name = sec_names[i];
        syms[nsym].shndx = (uint16_t)(i + 1);
        syms[nsym].bind = 0;
        syms[nsym].type = 3; /* SECTION */
        nsym++;
    }
    /* Static definitions (locals). */
    for (uint32_t i = 0; i < agg.nsym; i++) {
        if (!agg.sym[i].is_static) continue;
        agg_sym_idx[i] = nsym;
        syms[nsym].name = agg.sym[i].name;
        syms[nsym].value = agg.sym[i].offset;
        syms[nsym].shndx = agg.sym[i].is_tls ? (agg.sym[i].is_tbss ? 11 : 10)
                                             : (agg.sym[i].is_code ? 1 : 3);
        syms[nsym].bind = 0;
        syms[nsym].type = agg.sym[i].is_tls ? 6 : (agg.sym[i].is_code ? 2 : 1);
        nsym++;
    }
    /* One local label per code reference for %pcrel_lo(). */
    for (uint32_t i = 0; i < agg.nref; i++) {
        if (agg.refs[i].off + 8u > code_len) continue;
        ref_lo_sym[i] = nsym;
        char *label = malloc(32);
        if (!label) cf_die(0, "out of memory");
        snprintf(label, 32, ".Lrv64_hi_%u", agg.refs[i].off);
        own_names[nsym] = label;
        syms[nsym].name = label;
        syms[nsym].value = agg.refs[i].off;
        syms[nsym].shndx = 1;
        syms[nsym].bind = 0;
        syms[nsym].type = 0;
        nsym++;
    }
    uint32_t debug_sym = nsym;
    if (debug) {
        for (unsigned i = 0; i < DW_SECTIONS; i++) {
            syms[nsym].name = cf_dwarf_names[i];
            syms[nsym].shndx = (uint16_t)(14u + i);
            syms[nsym].bind = 0;
            syms[nsym].type = 3; /* SECTION */
            nsym++;
        }
    }
    /* Global definitions. */
    for (uint32_t i = 0; i < agg.nsym; i++) {
        if (agg.sym[i].is_static) continue;
        agg_sym_idx[i] = nsym;
        syms[nsym].name = agg.sym[i].name;
        syms[nsym].value = agg.sym[i].offset;
        syms[nsym].shndx = agg.sym[i].is_tls ? (agg.sym[i].is_tbss ? 11 : 10)
                                             : (agg.sym[i].is_code ? 1 : 3);
        syms[nsym].bind = 1;
        syms[nsym].other = agg.sym[i].other;
        syms[nsym].type = agg.sym[i].is_tls ? 6 : (agg.sym[i].is_code ? 2 : 1);
        nsym++;
    }
    uint32_t first_global = nsym;
    for (uint32_t i = 0; i < agg.nsym; i++) {
        if (agg.sym[i].is_static) continue;
        first_global = agg_sym_idx[i];
        if (i == 0) break;
    }
    /* Recompute first global precisely: it is the first non-local symbol. */
    first_global = nsym;
    for (uint32_t i = 1; i < nsym; i++) {
        if (syms[i].bind != 0) { first_global = i; break; }
    }
    #define RV64_UNDEF(dst_, name_) do { \
        const char *_nm = (name_); uint32_t _id = UINT32_MAX; \
        for (uint32_t _i = 1; _i < nsym; _i++) \
            if (syms[_i].shndx == 0 && !strcmp(syms[_i].name, _nm)) { _id = _i; break; } \
        if (_id == UINT32_MAX) { \
            _id = nsym++; syms[_id].name = _nm; own_names[_id] = rv64strdup(_nm); \
            syms[_id].name = own_names[_id]; syms[_id].bind = 1; syms[_id].type = 0; \
        } \
        (dst_) = _id; \
    } while (0)

    RvRela *trel = NULL; uint32_t ntr = 0, ctr = 0;
    RvRela *drel = NULL; uint32_t ndr = 0, cdr = 0;
    for (uint32_t i = 0; i < agg.nref; i++) {
        Rv64Ref *r = &agg.refs[i];
        if (r->off + 8u > code_len) continue;
        uint32_t symidx;
        int64_t addend = 0;
        bool got = r->got != 0 && r->tls != 2;
        if (r->space == 3) {
            int gid = rv64_find_global(&agg, r->name);
            if (gid >= 0) symidx = agg_sym_idx[gid];
            else {
                RV64_UNDEF(symidx, r->name);
                if (r->tls) syms[symidx].type = 6; /* STT_TLS */
            }
            if (r->tls) syms[symidx].type = 6;
        } else if (r->space == 4) {
            if (r->target >= agg.nsym || !agg.sym[r->target].is_tls) {
                fprintf(stderr, "cfabric: invalid RV64 TLS reference\n");
                return 1;
            }
            symidx = agg_sym_idx[r->target];
        } else if (r->space == 2) {
            symidx = 2; /* .rodata section symbol */
            addend = r->target;
        } else {
            rv64_resolve_def(&agg, r->space, r->target, agg_sym_idx, &symidx, &addend);
        }
        if (r->tls == 3) {
            if (r->off + 16u > code_len) continue;
            trel = rv64grow(trel, &ctr, ntr + 4, sizeof(*trel));
            trel[ntr++] = (RvRela){r->off, symidx, 62u, addend};      /* TLSDESC_HI20 */
            trel[ntr++] = (RvRela){r->off + 4u, ref_lo_sym[i], 63u, 0}; /* TLSDESC_LOAD_LO12 */
            trel[ntr++] = (RvRela){r->off + 8u, ref_lo_sym[i], 64u, 0}; /* TLSDESC_ADD_LO12 */
            trel[ntr++] = (RvRela){r->off + 12u, ref_lo_sym[i], 65u, 0}; /* TLSDESC_CALL */
            continue;
        }
        uint32_t rd = r->reg;
        uint32_t w1;
        if (got)
            w1 = (3u << 12) | (rd << 15) | (rd << 7) | 0x03u; /* ld rd,0(rd) */
        else
            w1 = (rd << 15) | (rd << 7) | 0x13u;             /* addi rd,rd,0 */
        rv64put32(code + r->off + 4u, w1);
        trel = rv64grow(trel, &ctr, ntr + 2, sizeof(*trel));
        uint32_t hi_type = r->tls == 2 ? 22u :
                           (r->tls == 1 ? 21u : (got ? 20u : 23u)); /* TLS_GD_HI20 / TLS_GOT_HI20 / GOT_HI20 / PCREL_HI20 */
        trel[ntr++] = (RvRela){r->off, symidx, hi_type, addend};
        trel[ntr++] = (RvRela){r->off + 4u, ref_lo_sym[i], 24u, 0};     /* PCREL_LO12_I */
    }
    for (uint32_t i = 0; i < agg.nptr; i++) {
        Rv64Ptr *p = &agg.ptr[i];
        if (p->off + (p->width ? p->width : 8u) > agg.data_len) continue;
        uint32_t symidx;
        int64_t addend = p->addend;
        if (p->space == 3) {
            int gid = rv64_find_global(&agg, p->name);
            if (gid >= 0) symidx = agg_sym_idx[gid];
            else RV64_UNDEF(symidx, p->name);
        } else if (p->space == 2) {
            symidx = 2;
            addend += p->target;
        } else {
            rv64_resolve_def(&agg, p->space, p->target, agg_sym_idx, &symidx, &addend);
        }
        uint8_t width = p->width ? p->width : 8u;
        memset(data + p->off, 0, width);
        drel = rv64grow(drel, &cdr, ndr + 1, sizeof(*drel));
        drel[ndr++] = (RvRela){p->off, symidx, width == 4u ? 1u : 2u, addend};
    }
    #undef RV64_UNDEF

    /* String table for section and symbol names. */
    uint32_t str_cap = 256, str_len = 1;
    uint8_t *strtab = calloc(1, str_cap);
    uint32_t *sym_name_off = calloc(nsym ? nsym : 1, sizeof(*sym_name_off));
    if (!strtab || !sym_name_off) cf_die(0, "out of memory");
    for (uint32_t i = 1; i < nsym; i++) {
        const char *nm = syms[i].name ? syms[i].name : "";
        size_t n = strlen(nm) + 1;
        if (str_len + n > str_cap) {
            while (str_len + n > str_cap) str_cap *= 2;
            strtab = realloc(strtab, str_cap);
            if (!strtab) cf_die(0, "out of memory");
        }
        sym_name_off[i] = str_len;
        memcpy(strtab + str_len, nm, n);
        str_len += (uint32_t)n;
    }

    static const char shnames_base[] = "\0.text\0.rodata\0.data\0.bss\0.rela.text\0.rela.data\0.tdata\0.tbss\0.rela.tdata\0.rela.tbss\0.symtab\0.strtab\0.shstrtab";
    uint32_t base_sh_len = (uint32_t)sizeof(shnames_base);
    uint32_t shcap = base_sh_len + 256 + DW_SECTIONS * 32;
    uint8_t *shstr = calloc(1, shcap);
    if (!shstr) cf_die(0, "out of memory");
    memcpy(shstr, shnames_base, base_sh_len);
    uint32_t sh_names_len = base_sh_len;
    uint32_t dbg_name_off[DW_SECTIONS], dbg_rel_name_off[DW_SECTIONS];
    memset(dbg_name_off, 0, sizeof(dbg_name_off));
    memset(dbg_rel_name_off, 0, sizeof(dbg_rel_name_off));
    uint32_t ndrel = 0;
    if (debug) {
        for (unsigned i = 0; i < DW_SECTIONS; i++) {
            const char *nm = cf_dwarf_names[i];
            uint32_t need = (uint32_t)strlen(nm) + 1;
            dbg_name_off[i] = sh_names_len;
            memcpy(shstr + sh_names_len, nm, need);
            sh_names_len += need;
            if (dw.section[i].count) {
                char rn[48];
                snprintf(rn, sizeof(rn), ".rela%s", nm);
                need = (uint32_t)strlen(rn) + 1;
                dbg_rel_name_off[i] = sh_names_len;
                memcpy(shstr + sh_names_len, rn, need);
                sh_names_len += need;
                ndrel++;
            }
        }
    }

    uint32_t symtab_size = nsym * 24u;
    uint32_t rela_text_size = ntr * 24u, rela_data_size = ndr * 24u;
    uint32_t offset = 64;
    uint32_t o_text = offset; offset += code_len; offset = rv64align(offset, 1);
    uint32_t o_ro = offset; offset += agg.str_len; offset = rv64align(offset, 8);
    uint32_t o_data = offset; offset += agg.data_len; offset = rv64align(offset, 8);
    uint32_t o_tdata = offset; offset += agg.tdata_len; offset = rv64align(offset, 8);
    uint32_t o_rela_tdata = offset; offset = rv64align(offset, 8);
    uint32_t o_rela_tbss = offset; offset = rv64align(offset, 8);
    uint32_t o_rela_text = offset; offset += rela_text_size; offset = rv64align(offset, 8);
    uint32_t o_rela_data = offset; offset += rela_data_size; offset = rv64align(offset, 8);
    uint32_t o_symtab = offset; offset += symtab_size; offset = rv64align(offset, 8);
    uint32_t o_strtab = offset; offset += str_len;
    uint32_t o_shstr = offset; offset += sh_names_len;
    uint32_t o_dbg[DW_SECTIONS], o_drel[DW_SECTIONS];
    memset(o_dbg, 0, sizeof(o_dbg));
    memset(o_drel, 0, sizeof(o_drel));
    if (debug) {
        for (unsigned i = 0; i < DW_SECTIONS; i++) {
            offset = rv64align(offset, 8);
            o_dbg[i] = offset;
            offset += dw.section[i].size;
        }
        for (unsigned i = 0; i < DW_SECTIONS; i++) {
            if (!dw.section[i].count) continue;
            offset = rv64align(offset, 8);
            o_drel[i] = offset;
            offset += dw.section[i].count * 24u;
        }
    }
    uint32_t o_shdr = rv64align(offset, 8);
    uint32_t nsec = 14u + (debug ? DW_SECTIONS + ndrel : 0u);
    uint32_t total = o_shdr + nsec * 64u;
    uint8_t *file = calloc(1, total);
    if (!file) cf_die(0, "out of memory");
    if (code_len) memcpy(file + o_text, code, code_len);
    if (agg.str_len) memcpy(file + o_ro, agg.str, agg.str_len);
    if (agg.data_len) memcpy(file + o_data, data, agg.data_len);
    if (agg.tdata_len) memcpy(file + o_tdata, tdata, agg.tdata_len);
    for (uint32_t i = 0; i < ntr; i++) {
        uint8_t *p = file + o_rela_text + i * 24u;
        rv64put64(p, trel[i].off);
        rv64put64(p + 8, ((uint64_t)trel[i].sym << 32) | trel[i].type);
        rv64put64(p + 16, (uint64_t)trel[i].addend);
    }
    for (uint32_t i = 0; i < ndr; i++) {
        uint8_t *p = file + o_rela_data + i * 24u;
        rv64put64(p, drel[i].off);
        rv64put64(p + 8, ((uint64_t)drel[i].sym << 32) | drel[i].type);
        rv64put64(p + 16, (uint64_t)drel[i].addend);
    }
    if (debug) {
        for (unsigned i = 0; i < DW_SECTIONS; i++) {
            DwarfSection *ds = &dw.section[i];
            if (ds->count) {
                for (uint32_t j = 0; j < ds->count; j++) {
                    DwarfRef ref = ds->refs[j];
                    uint32_t sym, type;
                    int64_t addend;
                    if (ref.target == DW_TEXT) {
                        sym = 1; /* .text section symbol */
                        type = 2; /* R_RISCV_64 */
                        addend = (int64_t)g_cf.cores[ref.core].jit_offset + ref.addend;
                        cf_dwarf_patch(ds, ref.offset, 0, 8);
                    } else {
                        sym = debug_sym + ref.target;
                        type = 1; /* R_RISCV_32 */
                        addend = ref.addend;
                        cf_dwarf_patch(ds, ref.offset, 0, 4);
                    }
                    uint8_t *p = file + o_drel[i] + j * 24u;
                    rv64put64(p, ref.offset);
                    rv64put64(p + 8, ((uint64_t)sym << 32) | type);
                    rv64put64(p + 16, (uint64_t)addend);
                }
            }
            if (ds->size) memcpy(file + o_dbg[i], ds->bytes, ds->size);
        }
    }
    for (uint32_t i = 1; i < nsym; i++) {
        uint8_t *p = file + o_symtab + i * 24u;
        rv64put32(p, sym_name_off[i]);
        p[4] = (uint8_t)((syms[i].bind << 4) | (syms[i].type & 0x0f));
        p[5] = syms[i].other;
        rv64put16(p + 6, syms[i].shndx);
        rv64put64(p + 8, syms[i].value);
    }
    memcpy(file + o_strtab, strtab, str_len);
    memcpy(file + o_shstr, shstr, sh_names_len);

    uint8_t *sh = file + o_shdr;
    #define RV64_SHDR(idx_, nameoff_, type_, flags_, addr_, off_, size_, link_, info_, align_, entsize_) do { \
        uint8_t *_p = sh + (idx_) * 64u; \
        rv64put32(_p + 0, (nameoff_)); rv64put32(_p + 4, (type_)); rv64put64(_p + 8, (flags_)); \
        rv64put64(_p + 16, (addr_)); rv64put64(_p + 24, (off_)); rv64put64(_p + 32, (size_)); \
        rv64put32(_p + 40, (link_)); rv64put32(_p + 44, (info_)); \
        rv64put64(_p + 48, (align_)); rv64put64(_p + 56, (entsize_)); \
    } while (0)
    uint32_t n_off = 1;
    uint32_t n_text = n_off; n_off += 6;
    uint32_t n_ro = n_off; n_off += 8;
    uint32_t n_data = n_off; n_off += 6;
    uint32_t n_bss = n_off; n_off += 5;
    uint32_t n_rt = n_off; n_off += 11;
    uint32_t n_rd = n_off; n_off += 11;
    uint32_t n_tdata = n_off; n_off += 7;
    uint32_t n_tbss = n_off; n_off += 6;
    uint32_t n_rtd = n_off; n_off += 12;
    uint32_t n_rtb = n_off; n_off += 11;
    uint32_t n_sym = n_off; n_off += 8;
    uint32_t n_str = n_off; n_off += 8;
    uint32_t n_shstr = n_off;
    RV64_SHDR(1, n_text, 1, 6, 0, o_text, code_len, 0, 0, 16, 0);
    RV64_SHDR(2, n_ro, 1, 2, 0, o_ro, agg.str_len, 0, 0, 1, 0);
    RV64_SHDR(3, n_data, 1, 3, 0, o_data, agg.data_len, 0, 0, 8, 0);
    RV64_SHDR(4, n_bss, 8, 3, 0, o_data + agg.data_len, 0, 0, 0, 8, 0);
    RV64_SHDR(5, n_rt, 4, 0x40, 0, o_rela_text, rela_text_size, 7, 1, 8, 24);
    RV64_SHDR(6, n_rd, 4, 0x40, 0, o_rela_data, rela_data_size, 7, 3, 8, 24);
    RV64_SHDR(7, n_sym, 2, 0, 0, o_symtab, symtab_size, 8, first_global, 8, 24);
    RV64_SHDR(8, n_str, 3, 0, 0, o_strtab, str_len, 0, 0, 1, 0);
    RV64_SHDR(9, n_shstr, 3, 0, 0, o_shstr, sh_names_len, 0, 0, 1, 0);
    RV64_SHDR(10, n_tdata, 1, 0x403, 0, o_tdata, agg.tdata_len, 0, 0,
              agg.tls_align ? agg.tls_align : 1, 0);
    RV64_SHDR(11, n_tbss, 8, 0x403, 0, o_tdata + agg.tdata_len, agg.tbss_size, 0, 0,
              agg.tls_align ? agg.tls_align : 1, 0);
    RV64_SHDR(12, n_rtd, 4, 0x40, 0, o_rela_tdata, 0, 7, 10, 8, 24);
    RV64_SHDR(13, n_rtb, 4, 0x40, 0, o_rela_tbss, 0, 7, 11, 8, 24);
    if (debug) {
        for (unsigned i = 0; i < DW_SECTIONS; i++)
            RV64_SHDR(14 + i, dbg_name_off[i], 1, 0, 0, o_dbg[i],
                      dw.section[i].size, 0, 0, 1, 0);
        unsigned ri = 14 + DW_SECTIONS;
        for (unsigned i = 0; i < DW_SECTIONS; i++) {
            if (!dw.section[i].count) continue;
            RV64_SHDR(ri++, dbg_rel_name_off[i], 4, 0x40, 0, o_drel[i],
                      dw.section[i].count * 24u, 7, 14 + i, 8, 24);
        }
    }
    #undef RV64_SHDR
    uint32_t e_flags = 4u | ((g_cf.cli_flags & CLI_DENSITY) ? 1u : 0u);
    static const uint8_t ident[16] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0};
    memcpy(file, ident, 7);
    file[7] = cf_elf_osabi_byte();
    rv64put16(file + 16, 1);    /* ET_REL */
    rv64put16(file + 18, 243);  /* EM_RISCV */
    rv64put32(file + 20, 1);
    rv64put64(file + 24, 0);
    rv64put64(file + 40, o_shdr);
    rv64put32(file + 48, e_flags);
    rv64put16(file + 52, 64);
    rv64put16(file + 54, 56);
    rv64put16(file + 56, 0);
    rv64put16(file + 58, 64);
    rv64put16(file + 60, (uint16_t)nsec);
    rv64put16(file + 62, 9);
    FILE *outf = fopen(path, "wb");
    bool ok = outf && fwrite(file, 1, total, outf) == total && fclose(outf) == 0;
    if (!ok) fprintf(stderr, "cfabric: cannot write '%s'\n", path);
    free(file); free(code); free(data); free(tdata); free(trel); free(drel);
    free(syms); free(agg_sym_idx); free(ref_lo_sym); free(sym_name_off);
    free(strtab); free(shstr);
    if (debug) cf_dwarf_free(&dw);
    for (uint32_t i = 0; i < maxsyms; i++) free(own_names[i]);
    free(own_names);
    rv64_free_agg(&agg);
    return ok ? 0 : 1;
}
