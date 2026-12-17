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
#include "frontend/frontend.h"
#include "util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t off;
    uint8_t  space;   /* 0 code, 1 data, 2 string, 3 extern */
    uint8_t  is_var, got;
    uint32_t target;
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
    uint8_t  is_code, is_static, is_export;
    uint32_t offset;
} Rv64Sym;

typedef struct {
    uint8_t *code; uint32_t code_len, code_cap;
    uint8_t *data; uint32_t data_len, data_cap;
    uint8_t *str;  uint32_t str_len,  str_cap;
    Rv64Ref *refs; uint32_t nref, ref_cap;
    Rv64Ptr *ptr;  uint32_t nptr, ptr_cap;
    Rv64Sym *sym;  uint32_t nsym, sym_cap;
} Rv64Agg;

typedef struct {
    uint8_t *buf; uint32_t size, cap, cursor;
    Rv64Ptr *ptrs; uint32_t nptr, cap_ptr;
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
    d->cursor = var->data_off;
    rv64_need(d, d->cursor);
}
static void rv64d_zeros(void *ctx, uint32_t count) {
    Rv64DataBuild *d = ctx; rv64_need(d, d->cursor + count); d->cursor += count;
}
static void rv64d_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    Rv64DataBuild *d = ctx; rv64_need(d, d->cursor + count);
    if (bytes) memcpy(d->buf + d->cursor, bytes, count);
    d->cursor += count;
}
static void rv64d_pointer(void *ctx, const GlobalInit *init) {
    Rv64DataBuild *d = ctx;
    uint32_t width = cf_mem_width(init->mem_kind);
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

static int rv64_snapshot(Rv64Agg *agg) {
    Rv64DataBuild xd = {0};
    rv64_need(&xd, g_cf.data_used);
    if (!cf_object_write_globals(&xd, &rv64_data_writer)) {
        free(xd.buf); free(xd.ptrs); return 1;
    }
    uint32_t code_base = rv64append(&agg->code, &agg->code_len, &agg->code_cap,
                                    g_cf.jit_buf, g_cf.jit_len);
    uint32_t str_base = rv64append(&agg->str, &agg->str_len, &agg->str_cap,
                                   g_cf.str_pool, g_cf.str_used);
    uint32_t data_base = rv64append(&agg->data, &agg->data_len, &agg->data_cap,
                                    xd.buf, xd.size);

    for (size_t i = 0; i < cf_object_ref_count(); i++) {
        uint32_t off, target;
        enum CfObjectTarget kind;
        unsigned reg;
        cf_object_ref_get(i, &off, &kind, &target, &reg);
        Rv64Ref rec;
        memset(&rec, 0, sizeof(rec));
        rec.off = code_base + off;
        rec.reg = (uint8_t)(reg & 31u);
        if (kind == CF_OBJ_TLS_GLOBAL || kind == CF_OBJ_TLS_EXTERN) {
            fprintf(stderr, "cfabric: TLS is not supported in self-contained RV64 objects\n");
            free(xd.buf); free(xd.ptrs); return 1;
        }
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
    free(xd.buf); free(xd.ptrs);

    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (!core->is_defined || !cf_core_has_body(core)) continue;
        Rv64Sym s;
        memset(&s, 0, sizeof(s));
        if (core->is_static) {
            char local[48];
            snprintf(local, sizeof(local), "cf.local.fn.%u", i);
            s.name = rv64strdup(local);
        } else s.name = rv64strdup(core->name);
        s.is_code = 1;
        s.is_static = core->is_static ? 1 : 0;
        s.is_export = (!core->is_static && !strstr(s.name, "__cf_")) ? 1 : 0;
        s.offset = code_base + core->jit_offset;
        agg->sym = rv64grow(agg->sym, &agg->sym_cap, agg->nsym + 1, sizeof(*agg->sym));
        agg->sym[agg->nsym++] = s;
    }
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        const GlobalVar *var = &g_cf.globals[i];
        if (var->replacement) continue;
        Rv64Sym s;
        memset(&s, 0, sizeof(s));
        if (var->is_static) {
            char local[48];
            snprintf(local, sizeof(local), "cf.local.data.%u", i);
            s.name = rv64strdup(local);
        } else s.name = rv64strdup(var->name);
        s.is_static = var->is_static ? 1 : 0;
        s.is_export = (!var->is_static && !strstr(s.name, "__cf_")) ? 1 : 0;
        s.offset = data_base + var->data_off;
        agg->sym = rv64grow(agg->sym, &agg->sym_cap, agg->nsym + 1, sizeof(*agg->sym));
        agg->sym[agg->nsym++] = s;
    }
    return 0;
}

static void rv64_free_agg(Rv64Agg *agg) {
    free(agg->code); free(agg->data); free(agg->str);
    for (uint32_t i = 0; i < agg->nref; i++) free(agg->refs[i].name);
    for (uint32_t i = 0; i < agg->nptr; i++) free(agg->ptr[i].name);
    for (uint32_t i = 0; i < agg->nsym; i++) free(agg->sym[i].name);
    free(agg->refs); free(agg->ptr); free(agg->sym);
    memset(agg, 0, sizeof(*agg));
}

typedef struct {
    const char *name;
    uint64_t    value;
    uint16_t    shndx;
    uint8_t     bind, type;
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
    uint32_t code_len = agg.code_len;
    uint8_t *code = malloc(code_len ? code_len : 1);
    uint8_t *data = malloc(agg.data_len ? agg.data_len : 1);
    if (!code || !data) cf_die(0, "out of memory");
    if (code_len) memcpy(code, agg.code, code_len);
    if (agg.data_len) memcpy(data, agg.data, agg.data_len);

    const char *sec_names[4] = {".text", ".rodata", ".data", ".bss"};
    uint32_t maxsyms = 8 + agg.nsym + agg.nref * 2 + agg.nptr * 2;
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
        syms[nsym].shndx = agg.sym[i].is_code ? 1 : 3;
        syms[nsym].bind = 0;
        syms[nsym].type = agg.sym[i].is_code ? 2 : 1;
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
    /* Global definitions. */
    for (uint32_t i = 0; i < agg.nsym; i++) {
        if (agg.sym[i].is_static) continue;
        agg_sym_idx[i] = nsym;
        syms[nsym].name = agg.sym[i].name;
        syms[nsym].value = agg.sym[i].offset;
        syms[nsym].shndx = agg.sym[i].is_code ? 1 : 3;
        syms[nsym].bind = 1;
        syms[nsym].type = agg.sym[i].is_code ? 2 : 1;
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
    #define RV64_UNDEF(name_) ({ \
        const char *_nm = (name_); uint32_t _id = UINT32_MAX; \
        for (uint32_t _i = 1; _i < nsym; _i++) \
            if (syms[_i].shndx == 0 && !strcmp(syms[_i].name, _nm)) { _id = _i; break; } \
        if (_id == UINT32_MAX) { \
            _id = nsym++; syms[_id].name = _nm; own_names[_id] = rv64strdup(_nm); \
            syms[_id].name = own_names[_id]; syms[_id].bind = 1; syms[_id].type = 0; \
        } \
        _id; })

    RvRela *trel = NULL; uint32_t ntr = 0, ctr = 0;
    RvRela *drel = NULL; uint32_t ndr = 0, cdr = 0;
    for (uint32_t i = 0; i < agg.nref; i++) {
        Rv64Ref *r = &agg.refs[i];
        if (r->off + 8u > code_len) continue;
        uint32_t symidx;
        int64_t addend = 0;
        bool got = r->got != 0;
        if (r->space == 3) {
            int gid = rv64_find_global(&agg, r->name);
            symidx = gid >= 0 ? agg_sym_idx[gid] : RV64_UNDEF(r->name);
        } else if (r->space == 2) {
            symidx = 2; /* .rodata section symbol */
            addend = r->target;
        } else {
            rv64_resolve_def(&agg, r->space, r->target, agg_sym_idx, &symidx, &addend);
        }
        uint32_t rd = r->reg;
        uint32_t w1;
        if (got)
            w1 = (3u << 12) | (rd << 15) | (rd << 7) | 0x03u; /* ld rd,0(rd) */
        else
            w1 = (rd << 15) | (rd << 7) | 0x13u;             /* addi rd,rd,0 */
        rv64put32(code + r->off + 4u, w1);
        trel = rv64grow(trel, &ctr, ntr + 2, sizeof(*trel));
        trel[ntr++] = (RvRela){r->off, symidx, got ? 20u : 23u, addend}; /* GOT_HI20 / PCREL_HI20 */
        trel[ntr++] = (RvRela){r->off + 4u, ref_lo_sym[i], 24u, 0};     /* PCREL_LO12_I */
    }
    for (uint32_t i = 0; i < agg.nptr; i++) {
        Rv64Ptr *p = &agg.ptr[i];
        if (p->off + (p->width ? p->width : 8u) > agg.data_len) continue;
        uint32_t symidx;
        int64_t addend = p->addend;
        if (p->space == 3) {
            int gid = rv64_find_global(&agg, p->name);
            symidx = gid >= 0 ? agg_sym_idx[gid] : RV64_UNDEF(p->name);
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

    const char *shnames = "\0.text\0.rodata\0.data\0.bss\0.rela.text\0.rela.data\0.symtab\0.strtab\0.shstrtab";
    uint32_t sh_names_len = (uint32_t)sizeof("\0.text\0.rodata\0.data\0.bss\0.rela.text\0.rela.data\0.symtab\0.strtab\0.shstrtab");

    uint32_t symtab_size = nsym * 24u;
    uint32_t rela_text_size = ntr * 24u, rela_data_size = ndr * 24u;
    uint32_t offset = 64;
    uint32_t o_text = offset; offset += code_len; offset = rv64align(offset, 1);
    uint32_t o_ro = offset; offset += agg.str_len; offset = rv64align(offset, 8);
    uint32_t o_data = offset; offset += agg.data_len; offset = rv64align(offset, 8);
    uint32_t o_rela_text = offset; offset += rela_text_size; offset = rv64align(offset, 8);
    uint32_t o_rela_data = offset; offset += rela_data_size; offset = rv64align(offset, 8);
    uint32_t o_symtab = offset; offset += symtab_size; offset = rv64align(offset, 8);
    uint32_t o_strtab = offset; offset += str_len;
    uint32_t o_shstr = offset; offset += sh_names_len;
    uint32_t o_shdr = rv64align(offset, 8);
    uint32_t nsec = 10;
    uint32_t total = o_shdr + nsec * 64u;
    uint8_t *file = calloc(1, total);
    if (!file) cf_die(0, "out of memory");
    if (code_len) memcpy(file + o_text, code, code_len);
    if (agg.str_len) memcpy(file + o_ro, agg.str, agg.str_len);
    if (agg.data_len) memcpy(file + o_data, data, agg.data_len);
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
    for (uint32_t i = 1; i < nsym; i++) {
        uint8_t *p = file + o_symtab + i * 24u;
        rv64put32(p, sym_name_off[i]);
        p[4] = (uint8_t)((syms[i].bind << 4) | (syms[i].type & 0x0f));
        rv64put16(p + 6, syms[i].shndx);
        rv64put64(p + 8, syms[i].value);
    }
    memcpy(file + o_strtab, strtab, str_len);
    memcpy(file + o_shstr, shnames, sh_names_len);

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
    free(file); free(code); free(data); free(trel); free(drel);
    free(syms); free(agg_sym_idx); free(ref_lo_sym); free(sym_name_off);
    free(strtab);
    for (uint32_t i = 0; i < maxsyms; i++) free(own_names[i]);
    free(own_names);
    rv64_free_agg(&agg);
    return ok ? 0 : 1;
}
