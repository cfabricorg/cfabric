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
#include <sys/stat.h>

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
    uint32_t *inits; uint32_t ninits, init_cap;
    uint32_t main_off;
    bool has_main;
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
    free(agg->refs); free(agg->ptr); free(agg->sym); free(agg->inits);
    memset(agg, 0, sizeof(*agg));
}

/* --- Self-contained RV64 ELF64 executable and shared-library writer ----- */
typedef struct {
    char name[CF_IDENT_SIZE];
} Rv64Import;

typedef struct {
    uint8_t *p;
    size_t len, cap;
} Rv64Buf;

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
    uint8_t is_code;
    uint32_t offset;
} Rv64Export;

static int rv64_export_cmp(const void *a, const void *b) {
    return strcmp(((const Rv64Export *)a)->name, ((const Rv64Export *)b)->name);
}

static int rv64_write_elf_image(Rv64Agg *agg, const char *path, bool shared,
                                const char *soname) {
    if (!shared && !agg->has_main) {
        fprintf(stderr, "cfabric: --exe requires main()\n");
        return 1;
    }
    Rv64Import *imports = calloc(64, sizeof(*imports));
    uint32_t nimports = 0, imp_cap = 64;
    if (!imports) cf_die(0, "out of memory");

    /* Resolve extern code references to definitions in the aggregate, or to
     * libc/libdl imports filled by R_RISCV_64 GOT relocations. */
    for (uint32_t i = 0; i < agg->nref; i++) {
        Rv64Ref *r = &agg->refs[i];
        if (r->space == 3) {
            int sid = rv64_img_lookup(agg, r->name);
            if (sid >= 0) {
                r->space = agg->sym[sid].is_code ? 0 : 1;
                r->target = agg->sym[sid].offset;
                r->got = 0;
            } else {
                uint32_t idx = nimports;
                for (uint32_t k = 0; k < nimports; k++)
                    if (!strcmp(imports[k].name, r->name)) { idx = k; break; }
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
                r->space = 3;
                r->target = idx;
                r->got = 1;
            }
        } else {
            r->got = 0;
        }
    }
    for (uint32_t i = 0; i < agg->nptr; i++) {
        Rv64Ptr *p = &agg->ptr[i];
        if (p->space == 3) {
            int sid = rv64_img_lookup(agg, p->name);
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
        bool have_start = false;
        for (uint32_t i = 0; i < nimports; i++)
            if (!strcmp(imports[i].name, "__libc_start_main")) { have_start = true; break; }
        if (!have_start) {
            if (nimports == imp_cap) {
                imp_cap *= 2;
                imports = realloc(imports, imp_cap * sizeof(*imports));
                if (!imports) cf_die(0, "out of memory");
            }
            memset(&imports[nimports], 0, sizeof(imports[nimports]));
            snprintf(imports[nimports].name, CF_IDENT_SIZE, "%s", "__libc_start_main");
            nimports++;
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
        exports[nexports].offset = sym->offset;
        nexports++;
    }
    qsort(exports, nexports, sizeof(*exports), rv64_export_cmp);

    const char *libc_name = cf_elf_libc_soname();
    const char *soname_s = soname && *soname ? soname : "libcfabric.so";
    const char *interp = cf_elf_interp_path();
    uint32_t interp_size = shared ? 0u : (uint32_t)strlen(interp) + 1;

    Rv64Buf dynstr = {0};
    rv64_buf_grow(&dynstr, 1); dynstr.p[dynstr.len++] = 0;
    uint32_t needed_off = rv64_buf_cstr(&dynstr, libc_name);
    uint32_t soname_off = 0;
    if (shared) soname_off = rv64_buf_cstr(&dynstr, soname_s);
    uint32_t *imp_name_off = calloc(nimports ? nimports : 1, sizeof(*imp_name_off));
    uint32_t *exp_name_off = calloc(nexports ? nexports : 1, sizeof(*exp_name_off));
    if (!imp_name_off || !exp_name_off) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < nimports; i++)
        imp_name_off[i] = rv64_buf_cstr(&dynstr, imports[i].name);
    for (uint32_t i = 0; i < nexports; i++)
        exp_name_off[i] = rv64_buf_cstr(&dynstr, exports[i].name);

    uint32_t code_size = agg->code_len;
    uint32_t entry_rel = rv64align(code_size, 16u);
    uint32_t entry_size = shared ? 0u : 512u;
    uint32_t text_size = shared ? rv64align(code_size, 16u)
                                : rv64align(entry_rel + entry_size, 16u);
    uint32_t const_size = agg->str_len;
    uint32_t data_size = agg->data_len;
    uint32_t nrelative = shared ? agg->nptr : 0u;
    uint32_t phnum = shared ? 4u : 5u;
    uint32_t hdr_size = 64u + phnum * 56u;
    uint32_t interp_off = hdr_size;
    uint32_t text_off_file = shared ? rv64align(hdr_size, 16u)
                                    : rv64align(interp_off + interp_size, 16u);
    uint64_t base = shared ? 0 : 0x400000ULL;
    uint32_t page = 0x1000u;
    uint64_t text_va = base + text_off_file;
    uint64_t entry_va = text_va + entry_rel;
    uint32_t const_off_file = rv64align(text_off_file + text_size, 16u);
    uint64_t const_va = base + const_off_file;

    uint32_t dynstr_off = rv64align(const_off_file + const_size, 8u);
    uint32_t dynstr_len = (uint32_t)dynstr.len;
    uint32_t dynsym_off = rv64align(dynstr_off + dynstr_len, 8u);
    uint32_t nsyms = 1u + nimports + nexports;
    uint32_t dynsym_size = nsyms * 24u;
    uint32_t nbucket = (nimports + nexports) ? nimports + nexports : 1u;
    uint32_t hash_off = rv64align(dynsym_off + dynsym_size, 8u);
    uint32_t hash_size = 8u + nbucket * 4u + nsyms * 4u;
    uint32_t rela_off = rv64align(hash_off + hash_size, 8u);
    uint32_t nrela = nimports + nrelative;
    uint32_t rela_size = nrela * 24u;
    uint32_t rx_end = rv64align(rela_off + rela_size, 16u);

    uint32_t data_off_file = rv64align(rx_end, page);
    uint32_t got_size = nimports * 8u;
    uint32_t data_rel = rv64align(got_size, 8u);
    uint32_t dynamic_rel = rv64align(data_rel + data_size, 8u);
    uint32_t dynamic_size = (shared ? 11u : 10u) * 16u;
    uint32_t rw_file_size = dynamic_rel + dynamic_size;
    uint32_t rw_memsz = rv64align(rw_file_size, page);
    uint64_t rw_va = base + data_off_file;
    uint64_t got_va = rw_va;
    uint64_t data_va = rw_va + data_rel;
    uint64_t dynamic_va = rw_va + dynamic_rel;
    uint64_t dynstr_va = base + dynstr_off, dynsym_va = base + dynsym_off;
    uint64_t hash_va = base + hash_off, rela_va = base + rela_off;
    uint64_t file_size = (uint64_t)data_off_file + rw_file_size;

    uint8_t *file = calloc((size_t)file_size, 1);
    if (!file) cf_die(0, "cannot allocate ELF image");
    if (!shared) memcpy(file + interp_off, interp, interp_size);
    uint8_t *text = file + text_off_file;
    if (code_size) memcpy(text, agg->code, code_size);
    if (const_size) memcpy(file + const_off_file, agg->str, const_size);
    if (data_size) memcpy(file + data_off_file + data_rel, agg->data, data_size);
    memcpy(file + dynstr_off, dynstr.p, dynstr.len);

    /* Patch the recorded auipc + addi/ld address pairs. */
    for (uint32_t i = 0; i < agg->nref; i++) {
        Rv64Ref *r = &agg->refs[i];
        if (r->off + 8u > code_size) continue;
        uint64_t target;
        bool got = r->space == 3;
        if (r->space == 0) target = text_va + r->target;
        else if (r->space == 1) target = data_va + r->target;
        else if (r->space == 2) target = const_va + r->target;
        else if (r->space == 3) target = got_va + (uint64_t)r->target * 8u;
        else { free(file); free(imports); free(exports); free(dynstr.p);
               free(imp_name_off); free(exp_name_off); return 1; }
        int64_t pc = (int64_t)(text_va + r->off);
        int64_t delta = (int64_t)target - pc;
        uint32_t hi; int32_t lo;
        rv64_pcrel_hi_lo(delta, &hi, &lo);
        uint32_t rd = r->reg & 31u;
        rv64put32(text + r->off, rv64_enc_u(hi, rd, 0x17u));
        rv64put32(text + r->off + 4u,
                  got ? rv64_enc_i(lo, rd, 3u, rd, 0x03u)
                      : rv64_enc_i(lo, rd, 0u, rd, 0x13u));
    }

    /* Startup stub: initialize the stack pointer/argv, optionally run the
     * global initializer cores, then call __libc_start_main through its GOT
     * slot.  RISC-V passes the atexit hook in a5. */
    if (!shared) {
        uint32_t ew = 0, words[128];
        for (unsigned i = 0; i < 128; i++) words[i] = 0x00100073u; /* ebreak */
        const unsigned sp = 2, ra = 1, t0 = 5;
        const unsigned a0 = 10, a1 = 11, a2 = 12, a3 = 13, a4 = 14, a5 = 15, a6 = 16;
        #define RV_EMIT(ins_) (words[ew++] = (ins_))
        RV_EMIT(rv64_enc_i(-16, sp, 0u, sp, 0x13u));      /* addi sp,sp,-16 */
        RV_EMIT(rv64_enc_s(0, a0, sp, 3u, 0x23u));        /* sd a0,0(sp) */
        for (uint32_t ii = 0; ii < agg->ninits; ii++) {
            uint64_t tgt = text_va + agg->inits[ii];
            int64_t delta = (int64_t)tgt - (int64_t)(entry_va + ew * 4u);
            uint32_t hi; int32_t lo;
            rv64_pcrel_hi_lo(delta, &hi, &lo);
            RV_EMIT(rv64_enc_u(hi, t0, 0x17u));           /* auipc t0 */
            RV_EMIT(rv64_enc_i(lo, t0, 0u, ra, 0x67u));   /* jalr ra,t0,lo */
        }
        RV_EMIT(rv64_enc_i(0, sp, 3u, a5, 0x03u));        /* ld a5,0(sp) */
        RV_EMIT(rv64_enc_i(16, sp, 0u, sp, 0x13u));       /* addi sp,sp,16 */
        RV_EMIT(rv64_enc_i(0, sp, 3u, a1, 0x03u));        /* ld a1,0(sp) argc */
        RV_EMIT(rv64_enc_i(8, sp, 0u, a2, 0x13u));        /* addi a2,sp,8 argv */
        uint64_t main_va = text_va + agg->main_off;
        {
            int64_t delta = (int64_t)main_va - (int64_t)(entry_va + ew * 4u);
            uint32_t hi; int32_t lo;
            rv64_pcrel_hi_lo(delta, &hi, &lo);
            RV_EMIT(rv64_enc_u(hi, a0, 0x17u));           /* auipc a0 */
            RV_EMIT(rv64_enc_i(lo, a0, 0u, a0, 0x13u));   /* addi a0,a0,lo */
        }
        RV_EMIT(rv64_enc_i(0, 0, 0u, a3, 0x13u));         /* li a3,0 */
        RV_EMIT(rv64_enc_i(0, 0, 0u, a4, 0x13u));         /* li a4,0 */
        RV_EMIT(rv64_enc_i(-16, sp, 7u, sp, 0x13u));      /* andi sp,sp,-16 */
        RV_EMIT(rv64_enc_i(0, sp, 0u, a6, 0x13u));        /* mv a6,sp */
        uint32_t start_idx = 0;
        for (uint32_t i = 0; i < nimports; i++)
            if (!strcmp(imports[i].name, "__libc_start_main")) { start_idx = i; break; }
        uint64_t slot = got_va + (uint64_t)start_idx * 8u;
        int64_t sdelta = (int64_t)slot - (int64_t)(entry_va + ew * 4u);
        uint32_t shi; int32_t slo;
        rv64_pcrel_hi_lo(sdelta, &shi, &slo);
        RV_EMIT(rv64_enc_u(shi, t0, 0x17u));              /* auipc t0 */
        RV_EMIT(rv64_enc_i(slo, t0, 3u, t0, 0x03u));      /* ld t0,lo(t0) */
        RV_EMIT(rv64_enc_i(0, t0, 0u, ra, 0x67u));        /* jalr ra,t0,0 */
        #undef RV_EMIT
        if (ew * 4u > entry_size) {
            fprintf(stderr, "cfabric: RV64 entry stub overflow\n");
            free(file); free(imports); free(exports); free(dynstr.p);
            free(imp_name_off); free(exp_name_off);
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
        se[4] = 0x10; /* STB_GLOBAL | STT_NOTYPE */
        rv64put16(se + 6, 0);
    }
    for (uint32_t i = 0; i < nexports; i++) {
        uint8_t *se = file + dynsym_off + (1u + nimports + i) * 24u;
        rv64put32(se + 0, exp_name_off[i]);
        se[4] = (uint8_t)(0x10 | (exports[i].is_code ? 2 : 1));
        rv64put16(se + 6, 1);
        uint64_t value = (exports[i].is_code ? text_va : data_va) + exports[i].offset;
        rv64put64(se + 8, value);
    }
    uint32_t *buckets = calloc(nbucket, 4), *chains = calloc(nsyms, 4);
    if (!buckets || !chains) cf_die(0, "out of memory");
    for (uint32_t idx = 1; idx < nsyms; idx++) {
        const char *nm = idx <= nimports ? imports[idx - 1].name
                                         : exports[idx - 1 - nimports].name;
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
    for (uint32_t i = 0; i < nimports; i++, ridx++) {
        uint8_t *re = file + rela_off + ridx * 24u;
        rv64put64(re + 0, got_va + (uint64_t)i * 8u);
        rv64put64(re + 8, ((uint64_t)(i + 1) << 32) | 2u); /* R_RISCV_64 */
        rv64put64(re + 16, 0);
    }
    if (shared) {
        for (uint32_t i = 0; i < agg->nptr; i++, ridx++) {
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
    } else {
        rv64_phdr(file + 64 + 0 * 56, 3, 4, interp_off, base + interp_off,
                  interp_size, interp_size, 1);
        rv64_phdr(file + 64 + 1 * 56, 1, 5, 0, base, rx_end, rx_end, page);
        rv64_phdr(file + 64 + 2 * 56, 1, 6, data_off_file, rw_va, rw_file_size,
                  rw_memsz, page);
        rv64_phdr(file + 64 + 3 * 56, 2, 6, data_off_file + dynamic_rel, dynamic_va,
                  dynamic_size, dynamic_size, 8);
        rv64_phdr(file + 64 + 4 * 56, 0x6474e551u, 6, 0, 0, 0, 0, 16);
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
    FILE *out = fopen(path, "wb");
    bool ok = out && fwrite(file, 1, (size_t)file_size, out) == (size_t)file_size &&
              fclose(out) == 0;
    if (!ok) fprintf(stderr, "cfabric: cannot write '%s'\n", path);
    free(file); free(imports); free(exports); free(dynstr.p);
    free(imp_name_off); free(exp_name_off);
    return ok ? 0 : 1;
}

int cf_rv64_write_elf_executable(const char *path) {
    Rv64Agg agg;
    memset(&agg, 0, sizeof(agg));
    if (rv64_snapshot(&agg)) { rv64_free_agg(&agg); return 1; }
    int rc = rv64_write_elf_image(&agg, path, false, NULL);
    rv64_free_agg(&agg);
    return rc;
}

int cf_rv64_write_elf_shared(const char *path, const char *soname) {
    Rv64Agg agg;
    memset(&agg, 0, sizeof(agg));
    if (rv64_snapshot(&agg)) { rv64_free_agg(&agg); return 1; }
    int rc = rv64_write_elf_image(&agg, path, true, soname);
    rv64_free_agg(&agg);
    return rc;
}

/* --- Read CFabric-generated RV64 ELF relocatable objects -------------- */
typedef struct {
    uint8_t space;      /* 0 code, 1 data/bss, 2 rodata, 3 undefined, 4 ignored */
    uint8_t is_code, is_global, is_var;
    uint32_t off;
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
                            int text_sec, int ro_sec, int data_sec, int bss_sec,
                            uint32_t code_base, uint32_t data_base, uint32_t bss_base,
                            uint32_t str_base, int64_t *addend, uint8_t *space,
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
    uint32_t base;
    if ((int)shndx == text_sec) { *space = 0; base = code_base; }
    else if (ro_sec >= 0 && (int)shndx == ro_sec) { *space = 2; base = str_base; }
    else if ((int)shndx == data_sec) { *space = 1; base = data_base; }
    else if (bss_sec >= 0 && (int)shndx == bss_sec) { *space = 1; base = bss_base; }
    else {
        fprintf(stderr, "cfabric: unsupported RV64 object section symbol '%s'\n", name);
        return 1;
    }
    *target = base + (uint32_t)value + (uint32_t)*addend;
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
    int text_sec = -1, ro_sec = -1, data_sec = -1, bss_sec = -1;
    int rtext_sec = -1, rdata_sec = -1, sym_sec = -1, str_sec = -1;
    for (uint32_t i = 0; i < shnum; i++) {
        const char *name = rv64_obj_shname(file, shoff, shentsize, i, shstr_off, shstr_size);
        if (!strcmp(name, ".text")) text_sec = (int)i;
        else if (!strcmp(name, ".rodata")) ro_sec = (int)i;
        else if (!strcmp(name, ".data")) data_sec = (int)i;
        else if (!strcmp(name, ".bss")) bss_sec = (int)i;
        else if (!strcmp(name, ".rela.text")) rtext_sec = (int)i;
        else if (!strcmp(name, ".rela.data")) rdata_sec = (int)i;
        else if (!strcmp(name, ".symtab")) sym_sec = (int)i;
        else if (!strcmp(name, ".strtab")) str_sec = (int)i;
    }
    if (text_sec < 0 || data_sec < 0 || sym_sec < 0 || str_sec < 0) {
        fprintf(stderr, "cfabric: '%s' has no .text/.data/.symtab sections\n", path);
        free(file);
        return 1;
    }
    #define RV64_SH(i_) (file + shoff + (uint64_t)(i_) * shentsize)
    uint64_t text_off64 = rv64rd64(RV64_SH(text_sec) + 24);
    uint64_t text_size64 = rv64rd64(RV64_SH(text_sec) + 32);
    uint64_t ro_off64 = ro_sec >= 0 ? rv64rd64(RV64_SH(ro_sec) + 24) : 0;
    uint64_t ro_size64 = ro_sec >= 0 ? rv64rd64(RV64_SH(ro_sec) + 32) : 0;
    uint64_t data_off64 = rv64rd64(RV64_SH(data_sec) + 24);
    uint64_t data_size64 = rv64rd64(RV64_SH(data_sec) + 32);
    uint64_t bss_size64 = bss_sec >= 0 ? rv64rd64(RV64_SH(bss_sec) + 32) : 0;
    if (text_off64 + text_size64 > fsize || ro_off64 + ro_size64 > fsize ||
        data_off64 + data_size64 > fsize ||
        text_size64 > UINT32_MAX || ro_size64 > UINT32_MAX ||
        data_size64 > UINT32_MAX || bss_size64 > UINT32_MAX) {
        fprintf(stderr, "cfabric: truncated RV64 ELF object '%s'\n", path);
        free(file);
        return 1;
    }
    uint32_t text_off = (uint32_t)text_off64, text_size = (uint32_t)text_size64;
    uint32_t ro_off = (uint32_t)ro_off64, ro_size = (uint32_t)ro_size64;
    uint32_t data_off = (uint32_t)data_off64, data_size = (uint32_t)data_size64;
    uint32_t bss_size = (uint32_t)bss_size64;

    uint8_t zeros[16] = {0};
    uint32_t pad = rv64align(agg->code_len, 16u) - agg->code_len;
    if (pad) rv64append(&agg->code, &agg->code_len, &agg->code_cap, zeros, pad);
    uint32_t code_base = agg->code_len;
    if (text_size) rv64append(&agg->code, &agg->code_len, &agg->code_cap,
                              file + text_off, text_size);

    pad = rv64align(agg->data_len, 8u) - agg->data_len;
    if (pad) rv64append(&agg->data, &agg->data_len, &agg->data_cap, zeros, pad);
    uint32_t data_base = agg->data_len;
    if (data_size) rv64append(&agg->data, &agg->data_len, &agg->data_cap,
                              file + data_off, data_size);
    uint32_t bss_base = agg->data_len;
    for (uint32_t left = bss_size; left > 0; ) {
        uint32_t n = left > (uint32_t)sizeof(zeros) ? (uint32_t)sizeof(zeros) : left;
        rv64append(&agg->data, &agg->data_len, &agg->data_cap, zeros, n);
        left -= n;
    }
    uint32_t str_base = agg->str_len;
    if (ro_size) rv64append(&agg->str, &agg->str_len, &agg->str_cap,
                            file + ro_off, ro_size);

    uint32_t sym_off = (uint32_t)rv64rd64(RV64_SH(sym_sec) + 24);
    uint64_t sym_size64 = rv64rd64(RV64_SH(sym_sec) + 32);
    uint32_t str_off = (uint32_t)rv64rd64(RV64_SH(str_sec) + 24);
    uint64_t str_size64 = rv64rd64(RV64_SH(str_sec) + 32);
    if ((uint64_t)sym_off + sym_size64 > fsize || (uint64_t)str_off + str_size64 > fsize ||
        sym_size64 % 24u != 0 || str_size64 > UINT32_MAX) {
        fprintf(stderr, "cfabric: malformed RV64 symbol table in '%s'\n", path);
        free(file);
        return 1;
    }
    uint32_t sym_size = (uint32_t)sym_size64, str_size = (uint32_t)str_size64;
    uint32_t sym_count = sym_size / 24u;
    const uint8_t *symtab = file + sym_off;
    Rv64ObjSym *objs = calloc(sym_count ? sym_count : 1, sizeof(*objs));
    if (!objs) cf_die(0, "out of memory");

    for (uint32_t i = 0; i < sym_count; i++) {
        const uint8_t *se = symtab + (uint64_t)i * 24u;
        uint32_t st_name = rv64rd32(se + 0);
        uint8_t info = se[4];
        uint16_t shndx = rv64rd16(se + 6);
        uint64_t value = rv64rd64(se + 8);
        int bind = info >> 4;
        int type = info & 0xf;
        const char *name = st_name < str_size ? (const char *)(file + str_off + st_name) : "";
        objs[i].name = name;
        objs[i].is_global = (bind == 1 || bind == 2);
        objs[i].is_var = (type == 1);
        objs[i].space = 4;
        if (i == 0) continue;
        if ((int)shndx == text_sec) {
            objs[i].space = 0;
            objs[i].is_code = 1;
            objs[i].off = code_base + (uint32_t)value;
        } else if ((int)shndx == data_sec) {
            objs[i].space = 1;
            objs[i].off = data_base + (uint32_t)value;
        } else if (bss_sec >= 0 && (int)shndx == bss_sec) {
            objs[i].space = 1;
            objs[i].off = bss_base + (uint32_t)value;
        } else if (ro_sec >= 0 && (int)shndx == ro_sec) {
            objs[i].space = 2;
            objs[i].off = str_base + (uint32_t)value;
        } else if (shndx == 0) {
            objs[i].space = 3;
        }
        /* Section symbols and labels in allocatable sections are used only
         * through the relocation resolver below. */
        if ((objs[i].space == 0 || objs[i].space == 1) && objs[i].is_global &&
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

    if (rtext_sec >= 0) {
        uint64_t roff64 = rv64rd64(RV64_SH(rtext_sec) + 24);
        uint64_t rsize64 = rv64rd64(RV64_SH(rtext_sec) + 32);
        if (roff64 + rsize64 > fsize || rsize64 > UINT32_MAX) {
            fprintf(stderr, "cfabric: malformed RV64 text relocations in '%s'\n", path);
            free(objs); free(file);
            return 1;
        }
        uint32_t roff = (uint32_t)roff64, rsize = (uint32_t)rsize64;
        for (uint32_t off = 0; off + 24 <= rsize; off += 24) {
            const uint8_t *re = file + roff + off;
            uint64_t r_offset = rv64rd64(re + 0);
            uint64_t r_info = rv64rd64(re + 8);
            int64_t r_addend = (int64_t)rv64rd64(re + 16);
            uint32_t symidx = (uint32_t)(r_info >> 32);
            uint32_t type = (uint32_t)r_info;
            if (type == 24) continue; /* R_RISCV_PCREL_LO12_I pairs with HI20 */
            if (type != 20 && type != 23) {
                fprintf(stderr, "cfabric: unsupported RV64 text relocation type %u in '%s'\n",
                        type, path);
                free(objs); free(file);
                return 1;
            }
            if (r_offset + 8 > text_size) {
                fprintf(stderr, "cfabric: RV64 text relocation out of range in '%s'\n", path);
                free(objs); free(file);
                return 1;
            }
            uint8_t space = 0, is_var = 0;
            uint32_t target = 0;
            char *name = NULL;
            if (rv64_obj_resolve(file, symtab, sym_count, str_off, str_size, symidx,
                                 text_sec, ro_sec, data_sec, bss_sec, code_base,
                                 data_base, bss_base, str_base, &r_addend,
                                 &space, &target, &is_var, &name)) {
                free(objs); free(file);
                return 1;
            }
            if (space == 3 && r_addend != 0) {
                fprintf(stderr, "cfabric: non-zero addend on RV64 external '%s' is unsupported\n",
                        name ? name : "");
                free(name); free(objs); free(file);
                return 1;
            }
            uint32_t word = rv64rd32(agg->code + (size_t)code_base + (size_t)r_offset);
            if ((word & 0x7fu) != 0x17u) {
                fprintf(stderr, "cfabric: RV64 relocation is not on an auipc in '%s'\n", path);
                free(name); free(objs); free(file);
                return 1;
            }
            Rv64Ref rec;
            memset(&rec, 0, sizeof(rec));
            rec.off = code_base + (uint32_t)r_offset;
            rec.space = space;
            rec.target = target;
            rec.got = (uint8_t)(space == 3 || type == 20);
            rec.is_var = is_var;
            rec.name = name;
            rec.reg = (uint8_t)((word >> 7) & 31u);
            agg->refs = rv64grow(agg->refs, &agg->ref_cap, agg->nref + 1, sizeof(*agg->refs));
            agg->refs[agg->nref++] = rec;
        }
    }

    if (rdata_sec >= 0) {
        uint64_t roff64 = rv64rd64(RV64_SH(rdata_sec) + 24);
        uint64_t rsize64 = rv64rd64(RV64_SH(rdata_sec) + 32);
        if (roff64 + rsize64 > fsize || rsize64 > UINT32_MAX) {
            fprintf(stderr, "cfabric: malformed RV64 data relocations in '%s'\n", path);
            free(objs); free(file);
            return 1;
        }
        uint32_t roff = (uint32_t)roff64, rsize = (uint32_t)rsize64;
        for (uint32_t off = 0; off + 24 <= rsize; off += 24) {
            const uint8_t *re = file + roff + off;
            uint64_t r_offset = rv64rd64(re + 0);
            uint64_t r_info = rv64rd64(re + 8);
            int64_t r_addend = (int64_t)rv64rd64(re + 16);
            uint32_t symidx = (uint32_t)(r_info >> 32);
            uint32_t type = (uint32_t)r_info;
            if (type != 1 && type != 2) {
                fprintf(stderr, "cfabric: unsupported RV64 data relocation type %u in '%s'\n",
                        type, path);
                free(objs); free(file);
                return 1;
            }
            uint32_t width = type == 1 ? 4u : 8u;
            if (r_offset + width > data_size) {
                fprintf(stderr, "cfabric: RV64 data relocation out of range in '%s'\n", path);
                free(objs); free(file);
                return 1;
            }
            uint8_t space = 0, is_var = 0;
            uint32_t target = 0;
            char *name = NULL;
            if (rv64_obj_resolve(file, symtab, sym_count, str_off, str_size, symidx,
                                 text_sec, ro_sec, data_sec, bss_sec, code_base,
                                 data_base, bss_base, str_base, &r_addend,
                                 &space, &target, &is_var, &name)) {
                free(objs); free(file);
                return 1;
            }
            Rv64Ptr p;
            memset(&p, 0, sizeof(p));
            p.off = data_base + (uint32_t)r_offset;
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
    #undef RV64_SH
    free(objs);
    free(file);
    return 0;
}

int cf_rv64_link_files(const char *const *paths, int count, const char *out_path,
                       bool shared) {
    if (count <= 0) cf_die(0, "--link requires at least one input file");
    Rv64Agg agg;
    memset(&agg, 0, sizeof(agg));
    uint32_t saved = g_cf.cli_flags;
    g_cf.cli_flags &= ~CLI_HOSTED_EXE;
    g_cf.cli_flags |= CLI_HOSTED_OBJ;
    for (int i = 0; i < count; i++) {
        size_t n = strlen(paths[i]);
        if (n >= 2 && (!strcmp(paths[i] + n - 2, ".o") || !strcmp(paths[i] + n - 2, ".a"))) {
            if (!strcmp(paths[i] + n - 2, ".a")) {
                fprintf(stderr, "cfabric: archives are not supported in self-contained linking ('%s')\n",
                        paths[i]);
                rv64_free_agg(&agg); g_cf.cli_flags = saved;
                return 1;
            }
            if (rv64_load_elf_object(&agg, paths[i])) {
                rv64_free_agg(&agg); g_cf.cli_flags = saved;
                return 1;
            }
            continue;
        }
        if (!((n >= 2 && !strcmp(paths[i] + n - 2, ".c")) ||
              (n >= 2 && !strcmp(paths[i] + n - 2, ".i")))) {
            fprintf(stderr, "cfabric: self-contained linking supports C sources or CFabric .o objects ('%s')\n",
                    paths[i]);
            rv64_free_agg(&agg); g_cf.cli_flags = saved;
            return 1;
        }
        const char *src = cf_load_source(paths[i]);
        if (!src) {
            fprintf(stderr, "%s\n", g_cf.last_err);
            rv64_free_agg(&agg); g_cf.cli_flags = saved;
            return 1;
        }
        cf_frontend_compile(CF_LANG_C, src, paths[i]);
        if (rv64_snapshot(&agg)) {
            rv64_free_agg(&agg); g_cf.cli_flags = saved;
            return 1;
        }
    }
    g_cf.cli_flags = saved;
    int rc = rv64_write_elf_image(&agg, out_path, shared, out_path);
    rv64_free_agg(&agg);
    if (rc == 0) chmod(out_path, 0755);
    return rc;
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
