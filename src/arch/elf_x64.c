/* Self-contained x86-64 Linux ELF64 executable writer (ET_EXEC). */
#include "cfabric_ir.h"
#include "arch/object.h"
#include "arch/cf_elf.h"
#include "arch/dwarf.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EX_BASE   0x400000ULL
#define EX_PAGE   0x1000u
#define EX_MAX_IMPORTS 512u
#define EX_R_X86_64_TPOFF64 18u

typedef struct {
    char name[CF_IDENT_SIZE];
    uint32_t thunk_off, got_off;
} ExImport;

static ExImport s_ex_imports[EX_MAX_IMPORTS];
static uint32_t s_ex_import_count;
static uint64_t s_ex_code_va;
static uint64_t s_ex_got_va;

static uint32_t ex_align(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }
static void ex_put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void ex_put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void ex_put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static int ex_find_import(const char *name) {
    for (uint32_t i = 0; i < s_ex_import_count; i++)
        if (!strcmp(s_ex_imports[i].name, name)) return (int)i;
    return -1;
}

static uint64_t ex_import_va(const char *name) {
    int i = ex_find_import(name);
    if (i < 0) cf_die(0, "ELF image: no import for '%s'", name);
    return s_ex_code_va + s_ex_imports[i].thunk_off;
}

static uint32_t ex_add_import(const char *name) {
    int existing = ex_find_import(name);
    if (existing >= 0) return (uint32_t)existing;
    if (s_ex_import_count >= EX_MAX_IMPORTS) cf_die(0, "too many ELF imports");
    snprintf(s_ex_imports[s_ex_import_count].name, CF_IDENT_SIZE, "%s", name);
    return s_ex_import_count++;
}

static uint64_t ex_got_va(const char *name) {
    int i = ex_find_import(name);
    if (i < 0) cf_die(0, "ELF image: no GOT slot for '%s'", name);
    return s_ex_got_va + (uint64_t)(uint32_t)i * 8u;
}

static void ex_phdr(uint8_t *p, uint32_t type, uint32_t flags, uint64_t off,
                    uint64_t vaddr, uint64_t filesz, uint64_t memsz, uint64_t align) {
    memset(p, 0, 56);
    ex_put32(p + 0, type); ex_put32(p + 4, flags);
    ex_put64(p + 8, off); ex_put64(p + 16, vaddr); ex_put64(p + 24, vaddr);
    ex_put64(p + 32, filesz); ex_put64(p + 40, memsz); ex_put64(p + 48, align);
}

/* Initial-exec TLS template builder shared by the direct x86-64 ELF writers.
 * TLS globals are collected separately from normal .data; initialized ones
 * populate .tdata bytes and zero-initialized ones contribute only to .tbss. */
typedef struct {
    uint32_t off, width;
    uint8_t sym_kind;
    uint32_t sym_id;
    int64_t val;
} ExTlsPtr;

typedef struct {
    uint8_t *tdata;
    uint32_t tdata_size, tdata_cap, tbss_size, align;
    uint32_t *g_off;
    uint8_t *g_tbss;
    uint32_t cursor;
    int current;
    bool skip;
    ExTlsPtr *ptrs;
    uint32_t nptr, ptr_cap;
} ExTlsBuild;

static uint32_t ex_tls_align_up(uint32_t v, uint32_t a) {
    if (a <= 1) return v;
    return (v + a - 1u) & ~(a - 1u);
}

static void ex_tls_need(ExTlsBuild *b, uint32_t limit) {
    if (limit <= b->tdata_cap) return;
    uint32_t cap = b->tdata_cap ? b->tdata_cap : 64;
    while (cap < limit) cap *= 2;
    uint8_t *grown = realloc(b->tdata, cap);
    if (!grown) cf_die(0, "cannot allocate x86-64 TLS template");
    memset(grown + b->tdata_cap, 0, cap - b->tdata_cap);
    b->tdata = grown;
    b->tdata_cap = cap;
}

static void ex_tls_begin(void *ctx, const GlobalVar *var, bool initialized) {
    ExTlsBuild *b = ctx;
    b->current = -1;
    b->skip = true;
    if (!var->thread_local) return;
    uint32_t id = (uint32_t)(var - g_cf.globals);
    uint32_t raw = var->alignment ? var->alignment : cf_type_align(var->type);
    if (raw < 1) raw = 1;
    uint32_t align = 1;
    while (align < raw && align < (1u << 20)) align <<= 1;
    if (align > b->align) b->align = align;
    if (initialized) {
        uint32_t off = ex_tls_align_up(b->tdata_size, align);
        uint32_t end = off + var->byte_size;
        ex_tls_need(b, end);
        if (end > b->tdata_size) memset(b->tdata + b->tdata_size, 0, end - b->tdata_size);
        b->tdata_size = end;
        b->g_off[id] = off;
        b->g_tbss[id] = 0;
        b->cursor = off;
    } else {
        uint32_t off = ex_tls_align_up(b->tbss_size, align);
        b->tbss_size = off + var->byte_size;
        b->g_off[id] = off;
        b->g_tbss[id] = 1;
        b->cursor = off;
    }
    b->current = (int)id;
    b->skip = false;
}

static void ex_tls_zeros(void *ctx, uint32_t count) {
    ExTlsBuild *b = ctx;
    if (b->skip) return;
    uint32_t id = (uint32_t)b->current;
    if (!b->g_tbss[id]) {
        ex_tls_need(b, b->cursor + count);
        memset(b->tdata + b->cursor, 0, count);
    }
    b->cursor += count;
}

static void ex_tls_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    ExTlsBuild *b = ctx;
    if (b->skip) return;
    uint32_t id = (uint32_t)b->current;
    if (!b->g_tbss[id]) {
        ex_tls_need(b, b->cursor + count);
        if (bytes) memcpy(b->tdata + b->cursor, bytes, count);
        else memset(b->tdata + b->cursor, 0, count);
    }
    b->cursor += count;
}

static void ex_tls_pointer(void *ctx, const GlobalInit *init) {
    ExTlsBuild *b = ctx;
    if (b->skip) return;
    uint32_t id = (uint32_t)b->current;
    if (b->g_tbss[id]) return;
    if (init->sym_kind == INIT_EXTERN)
        cf_die(0, "external pointer initializers in x86-64 TLS templates are unsupported");
    uint32_t width = cf_mem_width(init->mem_kind);
    ex_tls_need(b, b->cursor + width);
    memset(b->tdata + b->cursor, 0, width);
    if (b->nptr == b->ptr_cap) {
        b->ptr_cap = b->ptr_cap ? b->ptr_cap * 2 : 8;
        b->ptrs = realloc(b->ptrs, b->ptr_cap * sizeof(*b->ptrs));
        if (!b->ptrs) cf_die(0, "cannot allocate x86-64 TLS pointers");
    }
    b->ptrs[b->nptr++] = (ExTlsPtr){b->cursor, width, init->sym_kind, init->sym_id, init->val};
    b->cursor += width;
}

static const CfObjectGlobals ex_tls_writer = {
    ex_tls_begin, ex_tls_zeros, ex_tls_bytes, ex_tls_pointer, NULL, NULL
};

static void ex_tls_build(ExTlsBuild *b) {
    memset(b, 0, sizeof(*b));
    uint32_t nglob = g_cf.global_count ? g_cf.global_count : 1;
    b->g_off = malloc(nglob * sizeof(*b->g_off));
    b->g_tbss = calloc(nglob, 1);
    b->align = 1;
    if (!b->g_off || !b->g_tbss) cf_die(0, "cannot allocate x86-64 TLS layout");
    for (uint32_t i = 0; i < nglob; i++) b->g_off[i] = UINT32_MAX;
    if (!cf_object_write_globals(b, &ex_tls_writer)) {
        free(b->g_off); free(b->g_tbss); free(b->tdata); free(b->ptrs);
        memset(b, 0, sizeof(*b));
        cf_die(0, "invalid x86-64 TLS layout");
    }
}

static uint32_t ex_tls_tbss_base(const ExTlsBuild *b) {
    return ex_tls_align_up(b->tdata_size, b->align);
}

static uint32_t ex_tls_memsz(const ExTlsBuild *b) {
    return ex_tls_tbss_base(b) + b->tbss_size;
}

static uint32_t ex_tls_final_off(const ExTlsBuild *b, uint32_t gid) {
    if (gid >= g_cf.global_count || b->g_off[gid] == UINT32_MAX) return 0;
    return b->g_tbss[gid] ? ex_tls_tbss_base(b) + b->g_off[gid] : b->g_off[gid];
}

static void ex_tls_free(ExTlsBuild *b) {
    free(b->tdata);
    free(b->g_off);
    free(b->g_tbss);
    free(b->ptrs);
    memset(b, 0, sizeof(*b));
}

typedef struct {
    char name[CF_IDENT_SIZE];
} ExTlsImport;

typedef struct {
    uint32_t off;
    uint32_t got_off;
    uint32_t sym_idx;
    uint32_t imp_idx;
    uint32_t gid;
    int64_t addend;
    uint8_t dynamic;
    uint8_t is_leader;
} ExTlsRef;

static uint32_t ex_tls_assign_got(ExTlsRef *refs, uint32_t n, uint32_t start) {
    uint32_t size = start;
    for (uint32_t i = 0; i < n; i++) {
        ExTlsRef *r = &refs[i];
        int32_t shared = -1;
        for (uint32_t j = 0; j < i; j++) {
            const ExTlsRef *p = &refs[j];
            bool same = p->dynamic == r->dynamic &&
                        (r->imp_idx != UINT32_MAX
                             ? p->imp_idx == r->imp_idx
                             : p->imp_idx == UINT32_MAX && p->gid == r->gid);
            if (same) { shared = (int32_t)j; break; }
        }
        if (shared >= 0) {
            r->got_off = refs[shared].got_off;
        } else {
            r->is_leader = 1;
            r->got_off = size;
            size += r->dynamic ? 16u : 8u;
        }
    }
    return size;
}

static const char *ex_extern_spelling(const ExternFn *ef, char *buf, size_t cap) {
    const char *nm = ef->asm_label ? g_cf.str_pool + ef->asm_label - 1 : ef->name;
    snprintf(buf, cap, "%s", nm);
    return buf;
}

static bool ex_tls_find_import(ExTlsImport *imports, uint32_t n, const char *name,
                               uint32_t *out) {
    for (uint32_t i = 0; i < n; i++) {
        if (!strcmp(imports[i].name, name)) { *out = i; return true; }
    }
    return false;
}

/* Resolve a TLS template pointer initializer to a fixed ET_EXEC value. */
static uint64_t ex_tls_pointer_value(const ExTlsPtr *p, uint64_t text_va,
                                     uint64_t data_va, uint64_t const_va) {
    uint64_t val = 0;
    switch (p->sym_kind) {
    case INIT_CORE:
        val = text_va + g_cf.cores[p->sym_id].jit_offset;
        break;
    case INIT_GLOBAL: {
        uint32_t def = cf_global_definition(p->sym_id);
        val = data_va + g_cf.globals[def].data_off;
        break;
    }
    case INIT_STRING:
        val = const_va + (uint64_t)p->val;
        break;
    case INIT_LABEL:
        val = text_va + cf_x64_label_offset(p->sym_id);
        break;
    default:
        break;
    }
    return val + (p->sym_kind == INIT_CORE || p->sym_kind == INIT_GLOBAL ||
                  p->sym_kind == INIT_LABEL ? (uint64_t)p->val : 0);
}

int cf_x64_write_elf_executable(const char *path, CfDwarf *dw) {
    if (g_cf.main_core_id < 0) {
        fprintf(stderr, "cfabric: --exe requires main()\n");
        return 1;
    }
    memset(s_ex_imports, 0, sizeof(s_ex_imports));
    s_ex_import_count = 0;
    for (uint32_t i = 0; ; i++) {
        const char *name = cf_x64_import_name(i);
        if (!name) break;
        ex_add_import(name);
    }
    bool direct_entry = cf_elf_direct_entry();
    bool freebsd_entry = g_cf.target_os == CF_OS_FREEBSD;
    bool netbsd_entry = g_cf.target_os == CF_OS_NETBSD;
    bool openbsd_entry = g_cf.target_os == CF_OS_OPENBSD;
    bool dragonfly_entry = g_cf.target_os == CF_OS_DRAGONFLY;
    ex_add_import(freebsd_entry ? "__libc_start1" :
                  netbsd_entry ? "_libc_init" :
                  openbsd_entry ? "_csu_finish" :
                  dragonfly_entry ? "_init_tls" :
                  (direct_entry ? "exit" : "__libc_start_main"));
    if (netbsd_entry || openbsd_entry) ex_add_import("exit");
    if (dragonfly_entry) {
        ex_add_import("_rtld_call_init");
        ex_add_import("atexit");
        ex_add_import("exit");
    }
    uint32_t nimports = s_ex_import_count;
    bool add_libm = false;
    for (uint32_t i = 0; i < nimports; i++)
        if (cf_elf_symbol_needs_libm(s_ex_imports[i].name)) { add_libm = true; break; }
    const char *libm_name = add_libm ? cf_elf_libm_soname() : NULL;
    add_libm = libm_name != NULL;
    ExTlsBuild tls;
    ex_tls_build(&tls);
    uint32_t tls_memsz = ex_tls_memsz(&tls);
    bool has_tls = tls_memsz > 0;
    uint32_t tls_pt_align = tls.align ? tls.align : 1u;
    uint32_t openbsd_tls_offset = ((tls_memsz + tls_pt_align - 1u) / tls_pt_align) * tls_pt_align;
    bool has_init = g_cf.init_core_id >= 0;
    const char *dpath = cf_debug_file_path();
    bool debug_split = dw && dpath && *dpath;

    uint32_t code_size = g_cf.jit_len;
    uint32_t entry_rel = ex_align(code_size, 16);
    uint32_t entry_size = (netbsd_entry || openbsd_entry || dragonfly_entry) ? 192u : 80u;
    uint32_t thunks_rel = ex_align(entry_rel + entry_size, 16);
    uint32_t thunk_size = nimports * 6u;
    uint32_t text_sec_end = thunks_rel + thunk_size;
    uint32_t const_size = g_cf.str_used;

    const char *interp = cf_elf_interp_path();
    uint32_t interp_size = (uint32_t)strlen(interp) + 1;
    uint32_t note_size = freebsd_entry ? 72u :
                         ((netbsd_entry || openbsd_entry) ? 24u :
                          (dragonfly_entry ? 28u : 0u));
    uint32_t phnum = (note_size ? 7u : 6u) + (has_tls ? 1u : 0u);
    uint32_t hdr_size = 64u + phnum * 56u;
    uint32_t interp_off = hdr_size;
    uint32_t note_off = ex_align(interp_off + interp_size, 4);
    uint32_t text_off = ex_align(note_off + note_size, 16);
    uint64_t text_va = EX_BASE + text_off;
    uint64_t code_va = text_va;
    if (dw) cf_dwarf_add_text_base(dw, code_va);
    uint64_t entry_va = code_va + entry_rel;
    uint64_t thunks_va = code_va + thunks_rel;
    uint32_t const_off = ex_align(text_off + text_sec_end, 16);
    uint64_t const_va = EX_BASE + const_off;

    /* Dynamic strings, symbols, hash and relocations. */
    uint32_t export_cap = g_cf.core_count + g_cf.global_count + 1;
    char (*exp_name)[CF_IDENT_SIZE + 2] = calloc(export_cap, sizeof(*exp_name));
    uint8_t *exp_is_code = calloc(export_cap, 1);
    uint8_t *exp_is_tls = calloc(export_cap, 1);
    uint32_t *exp_core = calloc(export_cap, sizeof(uint32_t));
    uint32_t *exp_global = calloc(export_cap, sizeof(uint32_t));
    uint32_t nexports = 0;
    if (!exp_name || !exp_is_code || !exp_is_tls || !exp_core || !exp_global) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (!core->is_defined || core->is_static || core->jit_offset >= g_cf.jit_len) continue;
        if (!strncmp(core->name, "__cf_", 5)) continue;
        if (core->visibility == VIS_HIDDEN || core->visibility == VIS_INTERNAL) continue;
        snprintf(exp_name[nexports], CF_IDENT_SIZE + 2, "%s", core->name);
        exp_is_code[nexports] = 1;
        exp_is_tls[nexports] = 0;
        exp_core[nexports++] = i;
    }
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        const GlobalVar *var = &g_cf.globals[i];
        if (var->replacement || var->is_static || !strncmp(var->name, "__cf_", 5)) continue;
        if (!cf_function_gc_init_live(var->data_off)) continue;
        if (var->visibility == VIS_HIDDEN || var->visibility == VIS_INTERNAL)
            continue;
        snprintf(exp_name[nexports], CF_IDENT_SIZE + 2, "%s", var->name);
        exp_is_code[nexports] = 0;
        exp_is_tls[nexports] = var->thread_local ? 1 : 0;
        exp_global[nexports++] = i;
    }

    uint32_t nvars = freebsd_entry ? 2u :
                     (netbsd_entry ? 3u : (dragonfly_entry ? 2u : 0u));
    uint32_t nglob = g_cf.global_count ? g_cf.global_count : 1;
    uint32_t *gid_dynsym = calloc(nglob, sizeof(*gid_dynsym));
    uint32_t *local_gids = calloc(nglob, sizeof(*local_gids));
    if (!gid_dynsym || !local_gids) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < nexports; i++)
        if (exp_is_tls[i]) gid_dynsym[exp_global[i]] = 1u + nimports + i;

    /* Collect TLS references, GOT slots and undefined TLS symbols. */
    ExTlsImport *tls_imports = NULL;
    uint32_t ntls_imports = 0, tls_imp_cap = 0;
    ExTlsRef *tls_refs = NULL;
    uint32_t ntls_refs = 0;
    size_t obj_refs = cf_object_ref_count();
    if (obj_refs) {
        tls_refs = calloc(obj_refs, sizeof(*tls_refs));
        if (!tls_refs) cf_die(0, "cannot allocate x86-64 TLS relocations");
    }
    for (size_t i = 0; i < obj_refs; i++) {
        uint32_t off, target; enum CfObjectTarget kind; unsigned reg;
        cf_object_ref_get(i, &off, &kind, &target, &reg);
        (void)reg;
        if (kind != CF_OBJ_TLS_GLOBAL && kind != CF_OBJ_TLS_EXTERN &&
            kind != CF_OBJ_TLSGD_GLOBAL && kind != CF_OBJ_TLSGD_EXTERN &&
            kind != CF_OBJ_TLSDESC_GLOBAL && kind != CF_OBJ_TLSDESC_EXTERN) continue;
        ExTlsRef ref = {0};
        ref.off = off;
        ref.dynamic = (kind == CF_OBJ_TLSDESC_GLOBAL || kind == CF_OBJ_TLSDESC_EXTERN) ? 2 :
                      (kind == CF_OBJ_TLSGD_GLOBAL || kind == CF_OBJ_TLSGD_EXTERN) ? 1 : 0;
        ref.imp_idx = UINT32_MAX;
        ref.gid = UINT32_MAX;
        if (kind == CF_OBJ_TLS_GLOBAL || kind == CF_OBJ_TLSGD_GLOBAL ||
            kind == CF_OBJ_TLSDESC_GLOBAL) {
            ref.gid = cf_global_definition(target);
        } else {
            if (target >= g_cf.extern_count) {
                fprintf(stderr, "cfabric: bad TLS extern reference\n");
                return 1;
            }
            char name[CF_IDENT_SIZE];
            ex_extern_spelling(&g_cf.externs[target], name, sizeof(name));
            if (openbsd_entry) {
                fprintf(stderr, "cfabric: OpenBSD executable cannot import TLS symbol '%s'\n", name);
                free(tls_refs); free(local_gids); free(gid_dynsym); ex_tls_free(&tls);
                free(exp_name); free(exp_is_code); free(exp_is_tls); free(exp_core); free(exp_global);
                return 1;
            }
            uint32_t idx;
            if (!ex_tls_find_import(tls_imports, ntls_imports, name, &idx)) {
                if (ntls_imports == tls_imp_cap) {
                    tls_imp_cap = tls_imp_cap ? tls_imp_cap * 2 : 8;
                    tls_imports = realloc(tls_imports, tls_imp_cap * sizeof(*tls_imports));
                    if (!tls_imports) cf_die(0, "cannot allocate x86-64 TLS imports");
                }
                idx = ntls_imports++;
                memset(&tls_imports[idx], 0, sizeof(tls_imports[idx]));
                snprintf(tls_imports[idx].name, sizeof(tls_imports[idx].name), "%s", name);
            }
            ref.imp_idx = idx;
            ref.addend = 0;
        }
        tls_refs[ntls_refs++] = ref;
    }
    uint32_t tls_got_size = ex_tls_assign_got(tls_refs, ntls_refs, nimports * 8u);
    uint32_t tls_import_base = 1u + nimports + nexports + nvars;
    uint32_t tls_local_base = tls_import_base + ntls_imports;
    uint32_t ntls_locals = 0;
    for (uint32_t gid = 0; gid < g_cf.global_count; gid++) {
        if (g_cf.globals[gid].replacement || !g_cf.globals[gid].thread_local) continue;
        if (gid_dynsym[gid]) continue;
        gid_dynsym[gid] = tls_local_base + ntls_locals;
        local_gids[ntls_locals++] = gid;
    }
    for (uint32_t i = 0; i < ntls_refs; i++) {
        ExTlsRef *r = &tls_refs[i];
        if (r->imp_idx != UINT32_MAX) {
            r->sym_idx = tls_import_base + r->imp_idx;
            r->addend = 0;
        } else {
            r->sym_idx = gid_dynsym[r->gid];
            r->addend = 0;
        }
    }

    size_t dynstr_cap = 80 + (size_t)(nimports + nexports + ntls_imports + ntls_locals) * (CF_IDENT_SIZE + 4);
    uint8_t *dynstr = calloc(1, dynstr_cap);
    uint32_t *name_off = calloc(nimports ? nimports : 1, sizeof(*name_off));
    uint32_t *exp_name_off = calloc(nexports ? nexports : 1, sizeof(*exp_name_off));
    uint32_t *tls_name_off = calloc(ntls_imports ? ntls_imports : 1, sizeof(*tls_name_off));
    uint32_t *local_name_off = calloc(ntls_locals ? ntls_locals : 1, sizeof(*local_name_off));
    if (!dynstr || !name_off || !exp_name_off || !tls_name_off || !local_name_off) cf_die(0, "out of memory");
    uint32_t dynstr_len = 1; /* leading NUL */
    uint32_t needed_off = dynstr_len;
    const char *libc_name = cf_elf_libc_soname();
    size_t libc_len = strlen(libc_name) + 1;
    memcpy(dynstr + dynstr_len, libc_name, libc_len);
    dynstr_len += (uint32_t)libc_len;
    uint32_t libm_needed_off = 0;
    if (add_libm) {
        libm_needed_off = dynstr_len;
        size_t libm_len = strlen(libm_name) + 1;
        memcpy(dynstr + dynstr_len, libm_name, libm_len);
        dynstr_len += (uint32_t)libm_len;
    }
    for (uint32_t i = 0; i < nimports; i++) {
        name_off[i] = dynstr_len;
        size_t n = strlen(s_ex_imports[i].name) + 1;
        if (dynstr_len + n > dynstr_cap) cf_die(0, "ELF string table overflow");
        memcpy(dynstr + dynstr_len, s_ex_imports[i].name, n);
        dynstr_len += (uint32_t)n;
    }
    for (uint32_t i = 0; i < nexports; i++) {
        exp_name_off[i] = dynstr_len;
        size_t n = strlen(exp_name[i]) + 1;
        if (dynstr_len + n > dynstr_cap) cf_die(0, "ELF string table overflow");
        memcpy(dynstr + dynstr_len, exp_name[i], n);
        dynstr_len += (uint32_t)n;
    }
    for (uint32_t i = 0; i < ntls_imports; i++) {
        tls_name_off[i] = dynstr_len;
        size_t n = strlen(tls_imports[i].name) + 1;
        if (dynstr_len + n > dynstr_cap) cf_die(0, "ELF string table overflow");
        memcpy(dynstr + dynstr_len, tls_imports[i].name, n);
        dynstr_len += (uint32_t)n;
    }
    for (uint32_t i = 0; i < ntls_locals; i++) {
        local_name_off[i] = dynstr_len;
        const char *nm = g_cf.globals[local_gids[i]].name;
        size_t n = strlen(nm) + 1;
        if (dynstr_len + n > dynstr_cap) cf_die(0, "ELF string table overflow");
        memcpy(dynstr + dynstr_len, nm, n);
        dynstr_len += (uint32_t)n;
    }
    uint32_t var_name_off[3] = {0, 0, 0};
    const char *var_names[3] = {"environ", "__progname", "__ps_strings"};
    if (dynstr_cap < dynstr_len + 32) { dynstr_cap = dynstr_len + 64; dynstr = realloc(dynstr, dynstr_cap); }
    for (uint32_t i = 0; i < nvars; i++) {
        var_name_off[i] = dynstr_len;
        size_t n = strlen(var_names[i]) + 1;
        memcpy(dynstr + dynstr_len, var_names[i], n);
        dynstr_len += (uint32_t)n;
    }
    uint32_t dynstr_off = ex_align(const_off + const_size, 8);
    uint32_t dynsym_off = ex_align(dynstr_off + dynstr_len, 8);
    uint32_t nglobal_syms = nimports + nexports + nvars + ntls_imports;
    uint32_t nsyms = 1u + nglobal_syms + ntls_locals;
    uint32_t dynsym_size = nsyms * 24u;
    uint32_t nbucket = nglobal_syms ? nglobal_syms : 1u;
    uint32_t hash_off = ex_align(dynsym_off + dynsym_size, 8);
    uint32_t hash_size = 8u + nbucket * 4u + nsyms * 4u;
    uint32_t rela_off = ex_align(hash_off + hash_size, 8);
    uint32_t ntls_rela = 0;
    if (!openbsd_entry)
        for (uint32_t i = 0; i < ntls_refs; i++)
            if (tls_refs[i].is_leader)
                ntls_rela += tls_refs[i].dynamic == 1 ? 2u : 1u;
    uint32_t rela_size = (nimports + ntls_rela) * 24u;
    uint32_t rx_end = ex_align(rela_off + rela_size, 16);

    uint32_t data_off_file = ex_align(rx_end, EX_PAGE);
    uint32_t got_size = tls_got_size;
    uint32_t data_rel = ex_align(got_size, 8);
    uint32_t data_size = g_cf.data_used;
    uint32_t tls_align = tls.align > 8 ? tls.align : 8;
    uint32_t tls_rel = ex_align(data_rel + data_size, tls_align);
    uint32_t exvars_rel = ex_align(tls_rel + tls.tdata_size, 8);
    uint32_t dynamic_rel = ex_align(exvars_rel + nvars * 8u, 8);
    uint32_t dynamic_size = (10u + (add_libm ? 1u : 0u)) * 16u;
    uint32_t rw_file_size = dynamic_rel + dynamic_size;
    uint32_t rw_used = rw_file_size;
    if (tls_rel + tls_memsz > rw_used) rw_used = tls_rel + tls_memsz;
    uint32_t rw_memsz = ex_align(rw_used, EX_PAGE);
    uint64_t rw_va = EX_BASE + data_off_file;
    uint64_t got_va = rw_va;
    uint64_t globals_va = rw_va + data_rel;
    uint64_t exvars_va = rw_va + exvars_rel;
    uint64_t dynamic_va = rw_va + dynamic_rel;
    uint64_t dynstr_va = EX_BASE + dynstr_off;
    uint64_t dynsym_va = EX_BASE + dynsym_off;
    uint64_t hash_va = EX_BASE + hash_off;
    uint64_t rela_va = EX_BASE + rela_off;
    uint64_t file_size = (uint64_t)data_off_file + rw_file_size;

    s_ex_code_va = code_va;
    s_ex_got_va = got_va;
    for (uint32_t i = 0; i < nimports; i++) {
        s_ex_imports[i].thunk_off = thunks_rel + i * 6u;
        s_ex_imports[i].got_off = i * 8u;
    }

    uint8_t *file = calloc((size_t)file_size, 1);
    if (!file) cf_die(0, "cannot allocate ELF image");
    memcpy(file + interp_off, interp, interp_size);
    if (freebsd_entry) {
        static const uint32_t note_types[3] = {1u, 4u, 2u};
        static const uint32_t note_descs[3] = {1405000u, 0u, 0u};
        for (unsigned ni = 0; ni < 3; ni++) {
            uint8_t *nt = file + note_off + ni * 24u;
            ex_put32(nt + 0, 8u);
            ex_put32(nt + 4, 4u);
            ex_put32(nt + 8, note_types[ni]);
            memcpy(nt + 12, "FreeBSD", 8);
            ex_put32(nt + 20, note_descs[ni]);
        }
    } else if (netbsd_entry) {
        uint8_t *nt = file + note_off;
        ex_put32(nt + 0, 7u);              /* namesz: "NetBSD\0" */
        ex_put32(nt + 4, 4u);              /* descsz */
        ex_put32(nt + 8, 1u);              /* NT_NETBSD_IDENT */
        memcpy(nt + 12, "NetBSD", 7);
        ex_put32(nt + 20, 1002000000u);    /* NetBSD 10.2 ABI version */
    } else if (openbsd_entry) {
        uint8_t *nt = file + note_off;
        ex_put32(nt + 0, 8u);              /* namesz: "OpenBSD\0" */
        ex_put32(nt + 4, 4u);              /* descsz */
        ex_put32(nt + 8, 1u);              /* NT_OPENBSD_IDENT */
        memcpy(nt + 12, "OpenBSD", 8);
        ex_put32(nt + 20, 0u);
    } else if (dragonfly_entry) {
        uint8_t *nt = file + note_off;
        ex_put32(nt + 0, 10u);             /* namesz: "DragonFly\0" */
        ex_put32(nt + 4, 4u);
        ex_put32(nt + 8, 1u);
        memcpy(nt + 12, "DragonFly", 10);
        ex_put32(nt + 24, 600402u);
    }
    if (const_size) memcpy(file + const_off, g_cf.str_pool, const_size);
    if (data_size) memcpy(file + data_off_file + data_rel, g_cf.data_arena, data_size);
    if (tls.tdata_size)
        memcpy(file + data_off_file + tls_rel, tls.tdata, tls.tdata_size);
    for (uint32_t i = 0; i < tls.nptr; i++) {
        const ExTlsPtr *p = &tls.ptrs[i];
        uint64_t value = ex_tls_pointer_value(p, text_va, globals_va, const_va);
        uint8_t *dst = file + data_off_file + tls_rel + p->off;
        if (p->width == 4) ex_put32(dst, (uint32_t)value);
        else ex_put64(dst, value);
    }
    memcpy(file + dynstr_off, dynstr, dynstr_len);
    for (uint32_t i = 0; i < nvars; i++) {
        uint64_t initv = (i == 1u) ? (uint64_t)(EX_BASE + dynstr_off) : 0u;
        ex_put64(file + data_off_file + exvars_rel + i * 8u, initv);
    }

    cf_fabric_write_enable();
    cf_x64_patch_image_ex(code_va, globals_va, const_va, false, ex_import_va, ex_got_va);
    memcpy(file + text_off, g_cf.jit_buf, g_cf.jit_len);
    cf_fabric_exec_enable();
    for (uint32_t i = 0; i < ntls_refs; i++) {
        const ExTlsRef *r = &tls_refs[i];
        if (r->off + 7u > code_size) {
            fprintf(stderr, "cfabric: x86-64 TLS reference out of range\n");
            return 1;
        }
        uint64_t slot_va = got_va + r->got_off;
        uint64_t next = text_va + r->off + 7u;
        ex_put32(file + text_off + r->off + 3u, (uint32_t)(int32_t)(slot_va - next));
        if (openbsd_entry && r->imp_idx == UINT32_MAX) {
            int64_t tpoff = (int64_t)ex_tls_final_off(&tls, r->gid) -
                            (int64_t)openbsd_tls_offset;
            ex_put64(file + data_off_file + r->got_off, (uint64_t)tpoff);
        }
    }

    for (uint32_t i = 0; i < nimports; i++) {
        uint8_t *t = file + text_off + s_ex_imports[i].thunk_off;
        uint64_t slot_va = got_va + i * 8u;
        uint64_t thunk_va = thunks_va + i * 6u;
        t[0] = 0xFF; t[1] = 0x25;
        ex_put32(t + 2, (uint32_t)(int64_t)(slot_va - (thunk_va + 6u)));
    }

    /* Entry stub: optionally run the initializer core, then call
     * __libc_start_main(main, argc, argv, 0, 0, 0, stack_end). */
    uint8_t *entry = file + text_off + entry_rel;
    uint32_t w = 0;
    uint64_t main_va = code_va + g_cf.cores[g_cf.main_core_id].jit_offset;
    if (freebsd_entry) {
        /* FreeBSD amd64 entry ABI: rdi = char **ap, rsi = cleanup hook.
         * __libc_start1(argc, argv, envp, cleanup, main) performs the C
         * runtime initialization that direct exit() bypasses. */
        entry[w++] = 0x48; entry[w++] = 0x83; entry[w++] = 0xE4; entry[w++] = 0xF0; /* and rsp,-16 */
        if (has_init) {
            entry[w++] = 0x57; /* push rdi */
            entry[w++] = 0x56; /* push rsi */
            uint64_t init_va = code_va + g_cf.cores[g_cf.init_core_id].jit_offset;
            entry[w++] = 0xE8;
            ex_put32(entry + w, (uint32_t)(int64_t)(init_va - (entry_va + w + 4u)));
            w += 4;
            entry[w++] = 0x5E; /* pop rsi */
            entry[w++] = 0x5F; /* pop rdi */
        }
        entry[w++] = 0x49; entry[w++] = 0x89; entry[w++] = 0xF1; /* mov r9,rsi */
        entry[w++] = 0x48; entry[w++] = 0x89; entry[w++] = 0xF8; /* mov rax,rdi */
        entry[w++] = 0x4C; entry[w++] = 0x63; entry[w++] = 0x10; /* movsxd r10,[rax] */
        entry[w++] = 0x48; entry[w++] = 0x8D; entry[w++] = 0x70; entry[w++] = 0x08; /* lea rsi,[rax+8] */
        entry[w++] = 0x4A; entry[w++] = 0x8D; entry[w++] = 0x54; entry[w++] = 0xD0; entry[w++] = 0x10;
        entry[w++] = 0x44; entry[w++] = 0x89; entry[w++] = 0xD7; /* mov edi,r10d */
        entry[w++] = 0x4C; entry[w++] = 0x89; entry[w++] = 0xC9; /* mov rcx,r9 */
        entry[w++] = 0x49; entry[w++] = 0xB8; ex_put64(entry + w, main_va); w += 8; /* movabs r8,main */
        uint64_t start_va = thunks_va + (uint32_t)ex_find_import("__libc_start1") * 6u;
        entry[w++] = 0xE8;
        ex_put32(entry + w, (uint32_t)(int64_t)(start_va - (entry_va + w + 4u)));
        w += 4;
        entry[w++] = 0x0F; entry[w++] = 0x0B; /* ud2 */
    } else if (netbsd_entry) {
        /* NetBSD amd64 entry ABI: rdx = cleanup, rbx = ps_strings.
         * NetBSD libc exports _libc_init but keeps ___start in crt0.o, so
         * perform the few startup steps here and call main directly. */
        entry[w++] = 0x48; entry[w++] = 0x83; entry[w++] = 0xE4; entry[w++] = 0xF0; /* and rsp,-16 */
        if (has_init) {
            entry[w++] = 0x53; /* push rbx */
            entry[w++] = 0x52; /* push rdx */
            uint64_t init_va = code_va + g_cf.cores[g_cf.init_core_id].jit_offset;
            entry[w++] = 0xE8;
            ex_put32(entry + w, (uint32_t)(int64_t)(init_va - (entry_va + w + 4u)));
            w += 4;
            entry[w++] = 0x5A; /* pop rdx */
            entry[w++] = 0x5B; /* pop rbx */
        }
        entry[w++] = 0x49; entry[w++] = 0x89; entry[w++] = 0xDC; /* mov r12,rbx (ps_strings) */
        entry[w++] = 0x4C; entry[w++] = 0x8B; entry[w++] = 0x2B; /* mov r13,[rbx] (argv) */
        entry[w++] = 0x44; entry[w++] = 0x8B; entry[w++] = 0x73; entry[w++] = 0x08; /* mov r14d,[rbx+8] (argc) */
        entry[w++] = 0x48; entry[w++] = 0x8B; entry[w++] = 0x43; entry[w++] = 0x10; /* mov rax,[rbx+16] (envp) */
        entry[w++] = 0x49; entry[w++] = 0x89; entry[w++] = 0xC7; /* mov r15,rax */
        entry[w++] = 0x49; entry[w++] = 0xBB; ex_put64(entry + w, exvars_va); w += 8; /* movabs r11,environ */
        entry[w++] = 0x49; entry[w++] = 0x89; entry[w++] = 0x03; /* mov [r11],rax */
        entry[w++] = 0x49; entry[w++] = 0xBB; ex_put64(entry + w, exvars_va + 16u); w += 8;
        entry[w++] = 0x49; entry[w++] = 0x89; entry[w++] = 0x1B; /* mov [__ps_strings],rbx */
        entry[w++] = 0x49; entry[w++] = 0x8B; entry[w++] = 0x45; entry[w++] = 0x00; /* mov rax,[r13] */
        entry[w++] = 0x48; entry[w++] = 0x85; entry[w++] = 0xC0; /* test rax,rax */
        uint32_t jnz_at = w;
        entry[w++] = 0x75; entry[w++] = 0x00; /* jnz have_progname */
        entry[w++] = 0x48; entry[w++] = 0xB8; ex_put64(entry + w, EX_BASE + dynstr_off); w += 8; /* movabs rax,empty */
        entry[jnz_at + 1] = (uint8_t)(w - (jnz_at + 2u));
        entry[w++] = 0x49; entry[w++] = 0xBB; ex_put64(entry + w, exvars_va + 8u); w += 8;
        entry[w++] = 0x49; entry[w++] = 0x89; entry[w++] = 0x03; /* mov [__progname],rax */
        uint64_t libc_init_va = thunks_va + (uint32_t)ex_find_import("_libc_init") * 6u;
        entry[w++] = 0xE8;
        ex_put32(entry + w, (uint32_t)(int64_t)(libc_init_va - (entry_va + w + 4u)));
        w += 4;
        entry[w++] = 0x44; entry[w++] = 0x89; entry[w++] = 0xF7; /* mov edi,r14d */
        entry[w++] = 0x4C; entry[w++] = 0x89; entry[w++] = 0xEE; /* mov rsi,r13 */
        entry[w++] = 0x4C; entry[w++] = 0x89; entry[w++] = 0xFA; /* mov rdx,r15 */
        entry[w++] = 0x49; entry[w++] = 0xB8; ex_put64(entry + w, main_va); w += 8; /* movabs r8,main */
        entry[w++] = 0x41; entry[w++] = 0xFF; entry[w++] = 0xD0; /* call r8 */
        entry[w++] = 0x89; entry[w++] = 0xC7; /* mov edi,eax */
        uint64_t exit_va = thunks_va + (uint32_t)ex_find_import("exit") * 6u;
        entry[w++] = 0xE8;
        ex_put32(entry + w, (uint32_t)(int64_t)(exit_va - (entry_va + w + 4u)));
        w += 4;
        entry[w++] = 0x0F; entry[w++] = 0x0B; /* ud2 */
    } else if (openbsd_entry) {
        /* OpenBSD amd64 entry ABI: rsp -> argc/argv/envp; rdx = cleanup.
         * libc exports _csu_finish(argv, envp, cleanup) which returns the
         * address of environ; then call main and libc exit. */
        entry[w++] = 0x49; entry[w++] = 0x89; entry[w++] = 0xE4; /* mov r12,rsp */
        entry[w++] = 0x48; entry[w++] = 0x83; entry[w++] = 0xE4; entry[w++] = 0xF0; /* and rsp,-16 */
        entry[w++] = 0x41; entry[w++] = 0x54; /* push r12 */
        entry[w++] = 0x52; /* push rdx */
        if (has_init) {
            uint64_t init_va = code_va + g_cf.cores[g_cf.init_core_id].jit_offset;
            entry[w++] = 0xE8;
            ex_put32(entry + w, (uint32_t)(int64_t)(init_va - (entry_va + w + 4u)));
            w += 4;
        }
        entry[w++] = 0x5A; /* pop rdx */
        entry[w++] = 0x41; entry[w++] = 0x5C; /* pop r12 */
        entry[w++] = 0x45; entry[w++] = 0x8B; entry[w++] = 0x2C; entry[w++] = 0x24; /* mov r13d,[r12] */
        entry[w++] = 0x4D; entry[w++] = 0x8D; entry[w++] = 0x74; entry[w++] = 0x24; entry[w++] = 0x08; /* lea r14,[r12+8] */
        entry[w++] = 0x4F; entry[w++] = 0x8D; entry[w++] = 0x7C; entry[w++] = 0xEC; entry[w++] = 0x10; /* lea r15,[r12+r13*8+16] */
        entry[w++] = 0x48; entry[w++] = 0x89; entry[w++] = 0xD3; /* mov rbx,rdx */
        entry[w++] = 0x4C; entry[w++] = 0x89; entry[w++] = 0xF7; /* mov rdi,r14 */
        entry[w++] = 0x4C; entry[w++] = 0x89; entry[w++] = 0xFE; /* mov rsi,r15 */
        entry[w++] = 0x48; entry[w++] = 0x89; entry[w++] = 0xDA; /* mov rdx,rbx */
        uint64_t csu_va = thunks_va + (uint32_t)ex_find_import("_csu_finish") * 6u;
        entry[w++] = 0xE8;
        ex_put32(entry + w, (uint32_t)(int64_t)(csu_va - (entry_va + w + 4u)));
        w += 4;
        entry[w++] = 0x48; entry[w++] = 0x8B; entry[w++] = 0x10; /* mov rdx,[rax] */
        entry[w++] = 0x44; entry[w++] = 0x89; entry[w++] = 0xEF; /* mov edi,r13d */
        entry[w++] = 0x4C; entry[w++] = 0x89; entry[w++] = 0xF6; /* mov rsi,r14 */
        entry[w++] = 0x49; entry[w++] = 0xB8; ex_put64(entry + w, main_va); w += 8;
        entry[w++] = 0x41; entry[w++] = 0xFF; entry[w++] = 0xD0; /* call r8 */
        entry[w++] = 0x89; entry[w++] = 0xC7; /* mov edi,eax */
        uint64_t exit_va = thunks_va + (uint32_t)ex_find_import("exit") * 6u;
        entry[w++] = 0xE8;
        ex_put32(entry + w, (uint32_t)(int64_t)(exit_va - (entry_va + w + 4u)));
        w += 4;
        entry[w++] = 0x0F; entry[w++] = 0x0B; /* ud2 */
    } else if (dragonfly_entry) {
        entry[w++] = 0x48; entry[w++] = 0x83; entry[w++] = 0xE4; entry[w++] = 0xF0; /* and rsp,-16 */
        entry[w++] = 0x57; /* push rdi (ap) */
        entry[w++] = 0x56; /* push rsi (cleanup) */
        uint64_t initva = thunks_va + (uint32_t)ex_find_import("_init_tls") * 6u;
        entry[w++] = 0xE8;
        ex_put32(entry + w, (uint32_t)(int64_t)(initva - (entry_va + w + 4u)));
        w += 4;
        uint64_t rtldva = thunks_va + (uint32_t)ex_find_import("_rtld_call_init") * 6u;
        entry[w++] = 0xE8;
        ex_put32(entry + w, (uint32_t)(int64_t)(rtldva - (entry_va + w + 4u)));
        w += 4;
        if (has_init) {
            uint64_t init_va = code_va + g_cf.cores[g_cf.init_core_id].jit_offset;
            entry[w++] = 0xE8;
            ex_put32(entry + w, (uint32_t)(int64_t)(init_va - (entry_va + w + 4u)));
            w += 4;
        }
        entry[w++] = 0x5E; /* pop rsi (cleanup) */
        entry[w++] = 0x5F; /* pop rdi (ap) */
        entry[w++] = 0x48; entry[w++] = 0x89; entry[w++] = 0xF3; /* mov rbx,rsi */
        entry[w++] = 0x48; entry[w++] = 0x89; entry[w++] = 0xF8; /* mov rax,rdi */
        entry[w++] = 0x4C; entry[w++] = 0x63; entry[w++] = 0x20; /* movsxd r12,dword [rax] */
        entry[w++] = 0x4C; entry[w++] = 0x8D; entry[w++] = 0x68; entry[w++] = 0x08; /* lea r13,[rax+8] */
        entry[w++] = 0x4A; entry[w++] = 0x8D; entry[w++] = 0x74; entry[w++] = 0xE0; entry[w++] = 0x10; /* lea r14,[rax+r12*8+16] */
        entry[w++] = 0x48; entry[w++] = 0x89; entry[w++] = 0xDF; /* mov rdi,rbx */
        uint64_t atxva = thunks_va + (uint32_t)ex_find_import("atexit") * 6u;
        entry[w++] = 0xE8;
        ex_put32(entry + w, (uint32_t)(int64_t)(atxva - (entry_va + w + 4u)));
        w += 4;
        entry[w++] = 0x44; entry[w++] = 0x89; entry[w++] = 0xE7; /* mov edi,r12d */
        entry[w++] = 0x4C; entry[w++] = 0x89; entry[w++] = 0xEE; /* mov rsi,r13 */
        entry[w++] = 0x4C; entry[w++] = 0x89; entry[w++] = 0xF2; /* mov rdx,r14 */
        entry[w++] = 0x49; entry[w++] = 0xB8; ex_put64(entry + w, main_va); w += 8;
        entry[w++] = 0x41; entry[w++] = 0xFF; entry[w++] = 0xD0; /* call r8 */
        entry[w++] = 0x89; entry[w++] = 0xC7; /* mov edi,eax */
        uint64_t exit_va = thunks_va + (uint32_t)ex_find_import("exit") * 6u;
        entry[w++] = 0xE8;
        ex_put32(entry + w, (uint32_t)(int64_t)(exit_va - (entry_va + w + 4u)));
        w += 4;
        entry[w++] = 0x0F; entry[w++] = 0x0B;
    } else {
    if (has_init) {
        uint64_t init_va = code_va + g_cf.cores[g_cf.init_core_id].jit_offset;
        entry[w++] = 0xE8;
        ex_put32(entry + w, (uint32_t)(int64_t)(init_va - (entry_va + w + 4u)));
        w += 4;
    }
    if (direct_entry) {
        entry[w++] = 0x48; entry[w++] = 0x8B; entry[w++] = 0x3C; entry[w++] = 0x24; /* mov rdi,[rsp] */
        entry[w++] = 0x48; entry[w++] = 0x8D; entry[w++] = 0x74; entry[w++] = 0x24; entry[w++] = 0x08; /* lea rsi,[rsp+8] */
        entry[w++] = 0x48; entry[w++] = 0x89; entry[w++] = 0xF8; /* mov rax,rdi */
        entry[w++] = 0x48; entry[w++] = 0x8D; entry[w++] = 0x54; entry[w++] = 0xC6; entry[w++] = 0x08; /* lea rdx,[rsi+rax*8+8] */
        entry[w++] = 0x48; entry[w++] = 0x83; entry[w++] = 0xE4; entry[w++] = 0xF0; /* and rsp,-16 */
        entry[w++] = 0xE8;
        ex_put32(entry + w, (uint32_t)(int64_t)(main_va - (entry_va + w + 4u)));
        w += 4;
        entry[w++] = 0x89; entry[w++] = 0xC7; /* mov edi,eax */
        int exit_idx = ex_find_import("exit");
        uint64_t exit_va = thunks_va + (uint32_t)exit_idx * 6u;
        entry[w++] = 0xE8;
        ex_put32(entry + w, (uint32_t)(int64_t)(exit_va - (entry_va + w + 4u)));
        w += 4;
        entry[w++] = 0x0F; entry[w++] = 0x0B; /* ud2 */
    } else {
        entry[w++] = 0x48; entry[w++] = 0x8B; entry[w++] = 0x34; entry[w++] = 0x24; /* mov rsi,[rsp] */
        entry[w++] = 0x48; entry[w++] = 0x8D; entry[w++] = 0x54; entry[w++] = 0x24; entry[w++] = 0x08; /* lea rdx,[rsp+8] */
        entry[w++] = 0x48; entry[w++] = 0x89; entry[w++] = 0xE0; /* mov rax,rsp */
        entry[w++] = 0x48; entry[w++] = 0x83; entry[w++] = 0xE4; entry[w++] = 0xF0; /* and rsp,-16 */
        entry[w++] = 0x48; entry[w++] = 0x83; entry[w++] = 0xEC; entry[w++] = 0x10; /* sub rsp,16 */
        entry[w++] = 0x48; entry[w++] = 0x89; entry[w++] = 0x04; entry[w++] = 0x24; /* mov [rsp],rax */
        entry[w++] = 0x48; entry[w++] = 0xBF; /* movabs rdi,imm64 */
        ex_put64(entry + w, main_va); w += 8;
        entry[w++] = 0x31; entry[w++] = 0xC9; /* xor ecx,ecx */
        entry[w++] = 0x45; entry[w++] = 0x31; entry[w++] = 0xC0; /* xor r8d,r8d */
        entry[w++] = 0x45; entry[w++] = 0x31; entry[w++] = 0xC9; /* xor r9d,r9d */
        int start_idx = ex_find_import("__libc_start_main");
        uint64_t start_va = thunks_va + (uint32_t)start_idx * 6u;
        entry[w++] = 0xE8;
        ex_put32(entry + w, (uint32_t)(int64_t)(start_va - (entry_va + w + 4u)));
        w += 4;
        entry[w++] = 0x0F; entry[w++] = 0x0B; /* ud2 */
    }
    }

    /* Dynsym. */
    for (uint32_t i = 0; i < nimports; i++) {
        uint8_t *se = file + dynsym_off + (i + 1u) * 24u;
        ex_put32(se + 0, name_off[i]);
        se[4] = 0x10; /* STB_GLOBAL | STT_NOTYPE */
        ex_put16(se + 6, 0);
    }
    for (uint32_t i = 0; i < nexports; i++) {
        uint8_t *se = file + dynsym_off + (1u + nimports + i) * 24u;
        ex_put32(se + 0, exp_name_off[i]);
        if (exp_is_tls[i]) {
            se[4] = 0x16; /* STB_GLOBAL | STT_TLS */
            ex_put16(se + 6, 1);
            uint32_t gid = exp_global[i];
            ex_put64(se + 8, ex_tls_final_off(&tls, gid));
            ex_put64(se + 16, g_cf.globals[gid].byte_size);
        } else {
            se[4] = (uint8_t)(0x10 | (exp_is_code[i] ? 2 : 1));
            ex_put16(se + 6, 1);
            uint64_t value = exp_is_code[i]
                ? code_va + g_cf.cores[exp_core[i]].jit_offset
                : globals_va + g_cf.globals[exp_global[i]].data_off;
            ex_put64(se + 8, value);
            ex_put64(se + 16, 0);
        }
    }
    for (uint32_t i = 0; i < nvars; i++) {
        uint8_t *se = file + dynsym_off + (1u + nimports + nexports + i) * 24u;
        ex_put32(se + 0, var_name_off[i]);
        se[4] = 0x11; /* STB_GLOBAL | STT_OBJECT */
        ex_put16(se + 6, 1);
        ex_put64(se + 8, exvars_va + i * 8u);
        ex_put64(se + 16, 8);
    }
    for (uint32_t i = 0; i < ntls_imports; i++) {
        uint8_t *se = file + dynsym_off + (1u + nimports + nexports + nvars + i) * 24u;
        ex_put32(se + 0, tls_name_off[i]);
        se[4] = 0x16; /* STB_GLOBAL | STT_TLS */
        ex_put16(se + 6, 0);
        ex_put64(se + 8, 0);
        ex_put64(se + 16, 0);
    }
    for (uint32_t i = 0; i < ntls_locals; i++) {
        uint32_t gid = local_gids[i];
        uint8_t *se = file + dynsym_off + (tls_local_base + i) * 24u;
        ex_put32(se + 0, local_name_off[i]);
        se[4] = 0x06; /* STB_LOCAL | STT_TLS */
        ex_put16(se + 6, 1);
        ex_put64(se + 8, ex_tls_final_off(&tls, gid));
        ex_put64(se + 16, g_cf.globals[gid].byte_size);
    }
    /* SysV hash. */
    uint32_t *buckets = calloc(nbucket, 4), *chains = calloc(nsyms, 4);
    if (!buckets || !chains) cf_die(0, "out of memory");
    for (uint32_t idx = 1; idx <= nglobal_syms; idx++) {
        const char *symname = idx <= nimports ? s_ex_imports[idx - 1].name
            : idx <= nimports + nexports ? exp_name[idx - 1 - nimports]
            : idx <= nimports + nexports + nvars ? var_names[idx - 1 - nimports - nexports]
            : tls_imports[idx - 1 - nimports - nexports - nvars].name;
        uint32_t h = 0;
        for (const char *q = symname; *q; q++) {
            h = (h << 4) + (uint8_t)*q;
            uint32_t g = h & 0xf0000000u;
            if (g) h ^= g >> 24;
            h &= ~g;
        }
        uint32_t b = h % nbucket;
        chains[idx] = buckets[b];
        buckets[b] = idx;
    }
    ex_put32(file + hash_off, nbucket);
    ex_put32(file + hash_off + 4, nsyms);
    for (uint32_t i = 0; i < nbucket; i++) ex_put32(file + hash_off + 8 + i * 4, buckets[i]);
    for (uint32_t i = 0; i < nsyms; i++)
        ex_put32(file + hash_off + 8 + nbucket * 4 + i * 4, chains[i]);
    free(buckets); free(chains);
    /* R_X86_64_GLOB_DAT = 6; rela entries for every GOT slot. */
    for (uint32_t i = 0; i < nimports; i++) {
        uint8_t *re = file + rela_off + i * 24u;
        ex_put64(re + 0, got_va + i * 8u);
        ex_put64(re + 8, ((uint64_t)(i + 1) << 32) | 6u);
        ex_put64(re + 16, 0);
    }
    if (!openbsd_entry) {
        uint32_t ri = nimports;
        for (uint32_t i = 0; i < ntls_refs; i++) {
            const ExTlsRef *r = &tls_refs[i];
            if (!r->is_leader) continue;
            if (r->dynamic == 1) {
                uint8_t *re = file + rela_off + ri * 24u;
                ex_put64(re + 0, got_va + r->got_off);
                ex_put64(re + 8, ((uint64_t)r->sym_idx << 32) | R_X86_64_DTPMOD64);
                ex_put64(re + 16, 0);
                ri++;
                re = file + rela_off + ri * 24u;
                ex_put64(re + 0, got_va + r->got_off + 8u);
                ex_put64(re + 8, ((uint64_t)r->sym_idx << 32) | R_X86_64_DTPOFF64);
                ex_put64(re + 16, 0);
                ri++;
                continue;
            }
            if (r->dynamic == 2) {
                uint8_t *re = file + rela_off + ri * 24u;
                ex_put64(re + 0, got_va + r->got_off);
                ex_put64(re + 8, ((uint64_t)r->sym_idx << 32) | R_X86_64_TLSDESC);
                ex_put64(re + 16, 0);
                ri++;
                continue;
            }
            uint8_t *re = file + rela_off + ri * 24u;
            ex_put64(re + 0, got_va + r->got_off);
            ex_put64(re + 8, ((uint64_t)r->sym_idx << 32) | EX_R_X86_64_TPOFF64);
            ex_put64(re + 16, (uint64_t)r->addend);
            ri++;
        }
    }
    /* Dynamic table. */
    uint8_t *dyn = file + data_off_file + dynamic_rel;
    uint64_t dynvals[12][2];
    unsigned ndyn = 0;
    dynvals[ndyn][0] = 1; dynvals[ndyn++][1] = needed_off;
    if (add_libm) { dynvals[ndyn][0] = 1; dynvals[ndyn++][1] = libm_needed_off; }
    dynvals[ndyn][0] = 4; dynvals[ndyn++][1] = hash_va;
    dynvals[ndyn][0] = 5; dynvals[ndyn++][1] = dynstr_va;
    dynvals[ndyn][0] = 6; dynvals[ndyn++][1] = dynsym_va;
    dynvals[ndyn][0] = 10; dynvals[ndyn++][1] = dynstr_len;
    dynvals[ndyn][0] = 11; dynvals[ndyn++][1] = 24;
    dynvals[ndyn][0] = 7; dynvals[ndyn++][1] = rela_va;
    dynvals[ndyn][0] = 8; dynvals[ndyn++][1] = rela_size;
    dynvals[ndyn][0] = 9; dynvals[ndyn++][1] = 24;
    dynvals[ndyn][0] = 0; dynvals[ndyn++][1] = 0;
    for (unsigned i = 0; i < ndyn; i++) {
        ex_put64(dyn + i * 16, dynvals[i][0]);
        ex_put64(dyn + i * 16 + 8, dynvals[i][1]);
    }
    /* Program headers and ELF header. */
    ex_phdr(file + 64 + 0 * 56, 6, 4, 64, EX_BASE + 64, phnum * 56, phnum * 56, 8);
    ex_phdr(file + 64 + 1 * 56, 3, 4, interp_off, EX_BASE + interp_off,
            interp_size, interp_size, 1);
    ex_phdr(file + 64 + 2 * 56, 1, 5, 0, EX_BASE, rx_end, rx_end, EX_PAGE);
    ex_phdr(file + 64 + 3 * 56, 1, 6, data_off_file, rw_va, rw_file_size,
            rw_memsz, EX_PAGE);
    ex_phdr(file + 64 + 4 * 56, 2, 6, data_off_file + dynamic_rel, dynamic_va,
            dynamic_size, dynamic_size, 8);
    ex_phdr(file + 64 + 5 * 56, 0x6474e551u, 6, 0, 0, 0, 0, 16);
    if (note_size)
        ex_phdr(file + 64 + 6 * 56, 4, 4, note_off, EX_BASE + note_off,
                note_size, note_size, 4);
    if (has_tls) {
        uint32_t tls_ph = 6u + (note_size ? 1u : 0u);
        ex_phdr(file + 64 + tls_ph * 56, 7, 4, data_off_file + tls_rel,
                rw_va + tls_rel, tls.tdata_size, tls_memsz,
                tls.align ? tls.align : 1);
    }
    static const uint8_t ident[16] = { 0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    memcpy(file, ident, 16);
    file[7] = cf_elf_osabi_byte();
    ex_put16(file + 16, 2);  /* ET_EXEC */
    ex_put16(file + 18, 62); /* EM_X86_64 */
    ex_put32(file + 20, 1);
    ex_put64(file + 24, entry_va);
    ex_put64(file + 32, 64);
    ex_put64(file + 40, 0);
    ex_put32(file + 48, 0);
    ex_put16(file + 52, 64);
    ex_put16(file + 54, 56);
    ex_put16(file + 56, (uint16_t)phnum);
    ex_put16(file + 58, 0);
    ex_put16(file + 60, 0);
    ex_put16(file + 62, 0);

    if (dw && !debug_split) {
        size_t length = (size_t)file_size;
        CfElfSectionInfo base[] = {
            {0},
            {".interp", 1, 2, EX_BASE + interp_off, interp_off, interp_size, 1, 0, 0, 0},
            {".text", 1, 6, text_va, text_off, text_sec_end, 16, 0, 0, 0},
            {".rodata", 1, 2, const_va, const_off, const_size, 16, 0, 0, 0},
            {".dynamic", 6, 3, dynamic_va, data_off_file + dynamic_rel, dynamic_size, 8, 16, 0, 0},
            {".got", 1, 3, got_va, data_off_file, got_size, 8, 0, 0, 0},
            {".data", 1, 3, globals_va, data_off_file + data_rel, data_size, 8, 0, 0, 0},
        };
        uint64_t shoff = 0;
        uint16_t shnum = 0, shstr = 0;
        cf_dwarf_elf_append(dw, &file, &length, base, sizeof(base) / sizeof(base[0]),
                            true, false, &shoff, &shnum, &shstr);
        file_size = length;
        ex_put64(file + 40, shoff);
        ex_put16(file + 58, 64);
        ex_put16(file + 60, shnum);
        ex_put16(file + 62, shstr);
    }
    FILE *out = fopen(path, "wb");
    bool ok = out && fwrite(file, 1, (size_t)file_size, out) == (size_t)file_size;
    if (out && fclose(out) != 0) ok = false;
    if (ok && debug_split)
        ok = cf_dwarf_elf_companion(dpath, dw, true, false, 62, 2, text_va, text_sec_end) == 0;
    free(file); free(dynstr); free(name_off); free(exp_name_off);
    free(exp_name); free(exp_is_code); free(exp_is_tls); free(exp_core); free(exp_global);
    free(tls_imports); free(tls_refs); free(tls_name_off); free(local_name_off);
    free(gid_dynsym); free(local_gids);
    ex_tls_free(&tls);
    if (!ok) {
        fprintf(stderr, "cfabric: cannot write '%s'\n", path);
        return 1;
    }
    return 0;
}
/* --- x86-64 PIC ELF shared library writer --------------------------------- */
typedef struct {
    char name[CF_IDENT_SIZE];
    uint32_t got_off;
} XShImport;

typedef struct {
    uint32_t loc;
    const GlobalInit *init;
} XShPtr;

typedef struct {
    uint8_t *data;
    uint32_t size;
    uint32_t cursor;
    XShPtr *ptrs;
    uint32_t nptr, ptr_cap;
    bool skip;
} XShData;

static void xsh_begin(void *ctx, const GlobalVar *var, bool initialized) {
    (void)initialized;
    XShData *d = ctx;
    d->skip = var->thread_local;
    d->cursor = var->data_off;
}
static void xsh_zeros(void *ctx, uint32_t count) {
    XShData *d = ctx;
    if (d->skip) { d->cursor += count; return; }
    if (d->cursor + count > d->size) cf_die(0, "x86-64 shared data overflow");
    d->cursor += count;
}
static void xsh_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    XShData *d = ctx;
    if (d->skip) { d->cursor += count; return; }
    if (d->cursor + count > d->size) cf_die(0, "x86-64 shared data overflow");
    memcpy(d->data + d->cursor, bytes, count);
    d->cursor += count;
}
static void xsh_pointer(void *ctx, const GlobalInit *init) {
    XShData *d = ctx;
    if (d->skip) { d->cursor += 8; return; }
    if (d->cursor + 8 > d->size) cf_die(0, "x86-64 shared data overflow");
    if (d->nptr == d->ptr_cap) {
        d->ptr_cap = d->ptr_cap ? d->ptr_cap * 2 : 16;
        d->ptrs = realloc(d->ptrs, d->ptr_cap * sizeof(*d->ptrs));
        if (!d->ptrs) cf_die(0, "out of memory");
    }
    d->ptrs[d->nptr++] = (XShPtr){ d->cursor, init };
    d->cursor += 8;
}

int cf_x64_write_elf_shared(const char *path, const char *soname) {
    XShImport *imports = calloc(64, sizeof(*imports));
    uint32_t nimports = 0, imp_cap = 64;
    int32_t *ext_import = malloc((g_cf.extern_count ? g_cf.extern_count : 1) * sizeof(*ext_import));
    if (!imports || !ext_import) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < g_cf.extern_count; i++) ext_import[i] = -1;
    (void)ext_import;
#define XSH_IMPORT(name_) ({ \
        const char *_nm = (name_); int _idx = -1; \
        for (uint32_t _i = 0; _i < nimports; _i++) \
            if (!strcmp(imports[_i].name, _nm)) { _idx = (int)_i; break; } \
        if (_idx < 0) { \
            if (nimports == imp_cap) { \
                imp_cap *= 2; \
                XShImport *g = realloc(imports, imp_cap * sizeof(*g)); \
                if (!g) cf_die(0, "out of memory"); \
                imports = g; \
            } \
            _idx = (int)nimports++; \
            snprintf(imports[_idx].name, CF_IDENT_SIZE, "%s", _nm); \
        } \
        _idx; \
    })
    ExTlsBuild tls;
    ex_tls_build(&tls);
    uint32_t tls_memsz = ex_tls_memsz(&tls);
    bool has_tls = tls_memsz > 0;
    /* Import externs referenced by code, and collect pointer initializers. */
    size_t nrefs = cf_object_ref_count();
    for (size_t ri = 0; ri < nrefs; ri++) {
        uint32_t off, target; enum CfObjectTarget kind; unsigned reg;
        cf_object_ref_get(ri, &off, &kind, &target, &reg);
        (void)off; (void)reg;
        if (kind == CF_OBJ_TLS_GLOBAL || kind == CF_OBJ_TLS_EXTERN ||
            kind == CF_OBJ_TLSGD_GLOBAL || kind == CF_OBJ_TLSGD_EXTERN) continue;
        if (kind == CF_OBJ_EXTERN) {
            const ExternFn *ef = &g_cf.externs[target];
            const char *nm = ef->asm_label ? g_cf.str_pool + ef->asm_label - 1 : ef->name;
            ext_import[target] = (int32_t)XSH_IMPORT(nm);
        }
    }
    /* Build the data image and collect pointer initializers. */
    XShData xd = { .size = g_cf.data_used };
    xd.data = calloc(xd.size ? xd.size : 1, 1);
    if (!xd.data) cf_die(0, "out of memory");
    const CfObjectGlobals gwriter = { xsh_begin, xsh_zeros, xsh_bytes, xsh_pointer, NULL, NULL };
    if (!cf_object_write_globals(&xd, &gwriter)) cf_die(0, "invalid global layout");
    for (uint32_t i = 0; i < xd.nptr; i++) {
        const GlobalInit *init = xd.ptrs[i].init;
        if (init->sym_kind == INIT_EXTERN) {
            const ExternFn *ef = &g_cf.externs[init->sym_id];
            const char *nm = ef->asm_label ? g_cf.str_pool + ef->asm_label - 1 : ef->name;
            ext_import[init->sym_id] = (int32_t)XSH_IMPORT(nm);
        }
    }
#undef XSH_IMPORT
    uint32_t *ext_imp_index = malloc((g_cf.extern_count ? g_cf.extern_count : 1) * sizeof(*ext_imp_index));
    if (!ext_imp_index) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < g_cf.extern_count; i++) ext_imp_index[i] = ext_import[i] >= 0 ? (uint32_t)ext_import[i] : 0;

    /* Export list: external functions and globals. */
    uint32_t export_cap = g_cf.core_count + g_cf.global_count + 1;
    char (*exp_name)[CF_IDENT_SIZE + 2] = calloc(export_cap, sizeof(*exp_name));
    uint8_t *exp_is_code = calloc(export_cap, 1);
    uint8_t *exp_is_tls = calloc(export_cap, 1);
    uint32_t *exp_core = calloc(export_cap, sizeof(uint32_t));
    uint32_t *exp_global = calloc(export_cap, sizeof(uint32_t));
    uint32_t nexports = 0;
    if (!exp_name || !exp_is_code || !exp_is_tls || !exp_core || !exp_global) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (!core->is_defined || core->is_static || core->jit_offset >= g_cf.jit_len) continue;
        if (!strncmp(core->name, "__cf_", 5)) continue;
        if (core->visibility == VIS_HIDDEN || core->visibility == VIS_INTERNAL) continue;
        snprintf(exp_name[nexports], CF_IDENT_SIZE + 2, "%s", core->name);
        exp_is_code[nexports] = 1;
        exp_is_tls[nexports] = 0;
        exp_core[nexports++] = i;
    }
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        const GlobalVar *var = &g_cf.globals[i];
        if (var->replacement || var->is_static || !strncmp(var->name, "__cf_", 5)) continue;
        if (var->visibility == VIS_HIDDEN || var->visibility == VIS_INTERNAL)
            continue;
        snprintf(exp_name[nexports], CF_IDENT_SIZE + 2, "%s", var->name);
        exp_is_code[nexports] = 0;
        exp_is_tls[nexports] = var->thread_local ? 1 : 0;
        exp_global[nexports++] = i;
    }
    uint32_t nglob = g_cf.global_count ? g_cf.global_count : 1;
    uint32_t *gid_dynsym = calloc(nglob, sizeof(*gid_dynsym));
    uint32_t *local_gids = calloc(nglob, sizeof(*local_gids));
    if (!gid_dynsym || !local_gids) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < nexports; i++)
        if (exp_is_tls[i]) gid_dynsym[exp_global[i]] = 1u + nimports + i;

    /* Collect TLS references, GOT slots and undefined TLS symbols. */
    ExTlsImport *tls_imports = NULL;
    uint32_t ntls_imports = 0, tls_imp_cap = 0;
    ExTlsRef *tls_refs = NULL;
    uint32_t ntls_refs = 0;
    if (nrefs) {
        tls_refs = calloc(nrefs, sizeof(*tls_refs));
        if (!tls_refs) cf_die(0, "cannot allocate x86-64 TLS relocations");
    }
    for (size_t ri = 0; ri < nrefs; ri++) {
        uint32_t off, target; enum CfObjectTarget kind; unsigned reg;
        cf_object_ref_get(ri, &off, &kind, &target, &reg);
        (void)reg;
        if (kind != CF_OBJ_TLS_GLOBAL && kind != CF_OBJ_TLS_EXTERN &&
            kind != CF_OBJ_TLSGD_GLOBAL && kind != CF_OBJ_TLSGD_EXTERN &&
            kind != CF_OBJ_TLSDESC_GLOBAL && kind != CF_OBJ_TLSDESC_EXTERN) continue;
        ExTlsRef ref = {0};
        ref.off = off;
        ref.dynamic = (kind == CF_OBJ_TLSDESC_GLOBAL || kind == CF_OBJ_TLSDESC_EXTERN) ? 2 :
                      (kind == CF_OBJ_TLSGD_GLOBAL || kind == CF_OBJ_TLSGD_EXTERN) ? 1 : 0;
        ref.imp_idx = UINT32_MAX;
        ref.gid = UINT32_MAX;
        if (kind == CF_OBJ_TLS_GLOBAL || kind == CF_OBJ_TLSGD_GLOBAL ||
            kind == CF_OBJ_TLSDESC_GLOBAL) {
            ref.gid = cf_global_definition(target);
        } else {
            if (target >= g_cf.extern_count) {
                fprintf(stderr, "cfabric: bad TLS extern reference\n");
                return 1;
            }
            char name[CF_IDENT_SIZE];
            ex_extern_spelling(&g_cf.externs[target], name, sizeof(name));
            uint32_t idx;
            if (!ex_tls_find_import(tls_imports, ntls_imports, name, &idx)) {
                if (ntls_imports == tls_imp_cap) {
                    tls_imp_cap = tls_imp_cap ? tls_imp_cap * 2 : 8;
                    tls_imports = realloc(tls_imports, tls_imp_cap * sizeof(*tls_imports));
                    if (!tls_imports) cf_die(0, "cannot allocate x86-64 TLS imports");
                }
                idx = ntls_imports++;
                memset(&tls_imports[idx], 0, sizeof(tls_imports[idx]));
                snprintf(tls_imports[idx].name, sizeof(tls_imports[idx].name), "%s", name);
            }
            ref.imp_idx = idx;
            ref.addend = 0;
        }
        tls_refs[ntls_refs++] = ref;
    }
    uint32_t tls_got_size = ex_tls_assign_got(tls_refs, ntls_refs, nimports * 8u);
    bool needs_static_tls = false;
    for (uint32_t i = 0; i < ntls_refs; i++)
        if (!tls_refs[i].dynamic) needs_static_tls = true;
    uint32_t tls_import_base = 1u + nimports + nexports;
    uint32_t tls_local_base = tls_import_base + ntls_imports;
    uint32_t ntls_locals = 0;
    for (uint32_t gid = 0; gid < g_cf.global_count; gid++) {
        if (g_cf.globals[gid].replacement || !g_cf.globals[gid].thread_local) continue;
        if (gid_dynsym[gid]) continue;
        gid_dynsym[gid] = tls_local_base + ntls_locals;
        local_gids[ntls_locals++] = gid;
    }
    for (uint32_t i = 0; i < ntls_refs; i++) {
        ExTlsRef *r = &tls_refs[i];
        if (r->imp_idx != UINT32_MAX) {
            r->sym_idx = tls_import_base + r->imp_idx;
            r->addend = 0;
        } else {
            r->sym_idx = gid_dynsym[r->gid];
            r->addend = 0;
        }
    }

    uint32_t nptr_internal = 0, nptr_extern = 0;
    for (uint32_t i = 0; i < xd.nptr; i++)
        if (xd.ptrs[i].init->sym_kind == INIT_EXTERN) nptr_extern++; else nptr_internal++;

    uint32_t code_size = g_cf.jit_len;
    uint32_t const_size = g_cf.str_used;
    uint32_t data_size = xd.size;
    uint32_t phnum = 4u + (has_tls ? 1u : 0u);
    uint32_t hdr_size = 64u + phnum * 56u;
    uint32_t text_off = ex_align(hdr_size, 16);
    uint32_t const_off = ex_align(text_off + code_size, 16);
    uint32_t dynstr_off = ex_align(const_off + const_size, 8);
    bool add_libm = false;
    for (uint32_t i = 0; i < nimports; i++)
        if (cf_elf_symbol_needs_libm(imports[i].name)) { add_libm = true; break; }
    const char *libm_name = add_libm ? cf_elf_libm_soname() : NULL;
    add_libm = libm_name != NULL;
    size_t dynstr_cap = 80 + (size_t)(nimports + nexports + ntls_imports + ntls_locals) * (CF_IDENT_SIZE + 4);
    uint8_t *dynstr = calloc(1, dynstr_cap);
    uint32_t *imp_name_off = calloc(nimports ? nimports : 1, sizeof(*imp_name_off));
    uint32_t *exp_name_off = calloc(nexports ? nexports : 1, sizeof(*exp_name_off));
    uint32_t *tls_name_off = calloc(ntls_imports ? ntls_imports : 1, sizeof(*tls_name_off));
    uint32_t *local_name_off = calloc(ntls_locals ? ntls_locals : 1, sizeof(*local_name_off));
    if (!dynstr || !imp_name_off || !exp_name_off || !tls_name_off || !local_name_off) cf_die(0, "out of memory");
    uint32_t dynstr_len = 1, needed_off = 1;
    const char *libc_name = cf_elf_libc_soname();
    size_t libc_len = strlen(libc_name) + 1;
    memcpy(dynstr + dynstr_len, libc_name, libc_len); dynstr_len += (uint32_t)libc_len;
    uint32_t libm_needed_off = 0;
    if (add_libm) {
        libm_needed_off = dynstr_len;
        size_t libm_len = strlen(libm_name) + 1;
        memcpy(dynstr + dynstr_len, libm_name, libm_len);
        dynstr_len += (uint32_t)libm_len;
    }
    uint32_t soname_off = dynstr_len;
    size_t son_len = strlen(soname && *soname ? soname : "libcfabric.so") + 1;
    memcpy(dynstr + dynstr_len, soname && *soname ? soname : "libcfabric.so", son_len);
    dynstr_len += (uint32_t)son_len;
    for (uint32_t i = 0; i < nimports; i++) {
        imp_name_off[i] = dynstr_len;
        size_t n = strlen(imports[i].name) + 1;
        if (dynstr_len + n > dynstr_cap) cf_die(0, "ELF string table overflow");
        memcpy(dynstr + dynstr_len, imports[i].name, n);
        dynstr_len += (uint32_t)n;
    }
    for (uint32_t i = 0; i < nexports; i++) {
        exp_name_off[i] = dynstr_len;
        size_t n = strlen(exp_name[i]) + 1;
        if (dynstr_len + n > dynstr_cap) cf_die(0, "ELF string table overflow");
        memcpy(dynstr + dynstr_len, exp_name[i], n);
        dynstr_len += (uint32_t)n;
    }
    for (uint32_t i = 0; i < ntls_imports; i++) {
        tls_name_off[i] = dynstr_len;
        size_t n = strlen(tls_imports[i].name) + 1;
        if (dynstr_len + n > dynstr_cap) cf_die(0, "ELF string table overflow");
        memcpy(dynstr + dynstr_len, tls_imports[i].name, n);
        dynstr_len += (uint32_t)n;
    }
    for (uint32_t i = 0; i < ntls_locals; i++) {
        local_name_off[i] = dynstr_len;
        const char *nm = g_cf.globals[local_gids[i]].name;
        size_t n = strlen(nm) + 1;
        if (dynstr_len + n > dynstr_cap) cf_die(0, "ELF string table overflow");
        memcpy(dynstr + dynstr_len, nm, n);
        dynstr_len += (uint32_t)n;
    }
    uint32_t dynsym_off = ex_align(dynstr_off + dynstr_len, 8);
    uint32_t nglobal_syms = nimports + nexports + ntls_imports;
    uint32_t nsyms = 1u + nglobal_syms + ntls_locals;
    uint32_t dynsym_size = nsyms * 24u;
    uint32_t nbucket = nglobal_syms ? nglobal_syms : 1u;
    uint32_t hash_off = ex_align(dynsym_off + dynsym_size, 8);
    uint32_t hash_size = 8u + nbucket * 4u + nsyms * 4u;
    uint32_t rela_off = ex_align(hash_off + hash_size, 8);
    uint32_t ntls_rela = 0;
    for (uint32_t i = 0; i < ntls_refs; i++)
        if (tls_refs[i].is_leader)
            ntls_rela += tls_refs[i].dynamic == 1 ? 2u : 1u;
    uint32_t rela_count = nimports + nptr_extern + nptr_internal + ntls_rela + tls.nptr;
    uint32_t rela_size = rela_count * 24u;
    uint32_t rx_end = ex_align(rela_off + rela_size, 16);
    uint32_t data_off = ex_align(rx_end, EX_PAGE);
    uint32_t got_size = tls_got_size;
    uint32_t data_rel = ex_align(got_size, 8);
    uint32_t tls_align = tls.align > 8 ? tls.align : 8;
    uint32_t tls_rel = ex_align(data_rel + data_size, tls_align);
    uint32_t dynamic_rel = ex_align(tls_rel + tls.tdata_size, 8);
    unsigned dyn_entries = 11u + (add_libm ? 1u : 0u) + (needs_static_tls ? 1u : 0u);
    uint32_t dynamic_size = dyn_entries * 16u;
    uint32_t rw_file_size = dynamic_rel + dynamic_size;
    uint32_t rw_used = rw_file_size;
    if (tls_rel + tls_memsz > rw_used) rw_used = tls_rel + tls_memsz;
    uint32_t rw_memsz = ex_align(rw_used, EX_PAGE);
    uint64_t text_va = text_off, const_va = const_off;
    uint64_t rw_va = data_off, got_va = rw_va;
    uint64_t data_va = rw_va + data_rel;
    uint64_t tls_va = rw_va + tls_rel;
    uint64_t dynamic_va = rw_va + dynamic_rel;
    uint64_t dynstr_va = dynstr_off, dynsym_va = dynsym_off;
    uint64_t hash_va = hash_off, rela_va = rela_off;
    uint64_t file_size = (uint64_t)data_off + rw_file_size;
    bool debug = (g_cf.cli_flags & CLI_DEBUG) != 0;
    CfDwarf dw;
    cf_dwarf_init(&dw);
    if (debug) {
        cf_dwarf_build(&dw, 0);
        cf_dwarf_add_text_base(&dw, text_va);
    }
    const char *dpath = cf_debug_file_path();
    bool debug_split = debug && dpath && *dpath;
    s_ex_code_va = text_va;
    for (uint32_t i = 0; i < nimports; i++) imports[i].got_off = i * 8u;

    uint8_t *file = calloc((size_t)file_size, 1);
    if (!file) cf_die(0, "out of memory");
    memcpy(file + text_off, g_cf.jit_buf, g_cf.jit_len);
    if (const_size) memcpy(file + const_off, g_cf.str_pool, const_size);
    if (data_size) memcpy(file + data_off + data_rel, xd.data, data_size);
    if (tls.tdata_size)
        memcpy(file + data_off + tls_rel, tls.tdata, tls.tdata_size);
    memcpy(file + dynstr_off, dynstr, dynstr_len);

    /* Patch the object-mode placeholder references (7 bytes each). */
    for (size_t ri = 0; ri < nrefs; ri++) {
        uint32_t off, target; enum CfObjectTarget kind; unsigned reg;
        cf_object_ref_get(ri, &off, &kind, &target, &reg);
        (void)reg;
        if (off + 7 > g_cf.jit_len) continue;
        uint64_t target_va = 0;
        bool got = false;
        switch (kind) {
        case CF_OBJ_GLOBAL: target_va = data_va + target; break;
        case CF_OBJ_STRING: target_va = const_va + target; break;
        case CF_OBJ_CORE:
            if (target >= g_cf.core_count || !g_cf.cores[target].is_defined) {
                fprintf(stderr, "cfabric: undefined core in ELF shared library\n");
                return 1;
            }
            target_va = text_va + g_cf.cores[target].jit_offset;
            break;
        case CF_OBJ_EXTERN:
            target_va = got_va + ext_imp_index[target] * 8u;
            got = true;
            break;
        default: continue;
        }
        uint8_t *insn = file + text_off + off;
        insn[1] = got ? 0x8B : 0x8D;
        int64_t disp = (int64_t)target_va - (int64_t)(text_va + off + 7u);
        ex_put32(insn + 3, (uint32_t)(int32_t)disp);
    }
    for (uint32_t i = 0; i < ntls_refs; i++) {
        const ExTlsRef *r = &tls_refs[i];
        if (r->off + 7u > code_size) {
            fprintf(stderr, "cfabric: x86-64 TLS reference out of range\n");
            return 1;
        }
        uint64_t slot_va = got_va + r->got_off;
        uint64_t next = text_va + r->off + 7u;
        ex_put32(file + text_off + r->off + 3u, (uint32_t)(int32_t)(slot_va - next));
    }

    /* Dynsym: imports, exports and undefined TLS symbols. */
    for (uint32_t i = 0; i < nimports; i++) {
        uint8_t *se = file + dynsym_off + (i + 1u) * 24u;
        ex_put32(se, imp_name_off[i]);
        se[4] = 0x10;
    }
    for (uint32_t i = 0; i < nexports; i++) {
        uint8_t *se = file + dynsym_off + (1u + nimports + i) * 24u;
        ex_put32(se, exp_name_off[i]);
        if (exp_is_tls[i]) {
            se[4] = 0x16; /* STB_GLOBAL | STT_TLS */
            ex_put16(se + 6, 1);
            uint32_t gid = exp_global[i];
            ex_put64(se + 8, ex_tls_final_off(&tls, gid));
            ex_put64(se + 16, g_cf.globals[gid].byte_size);
        } else {
            se[4] = (uint8_t)(0x10 | (exp_is_code[i] ? 2 : 1));
            ex_put16(se + 6, 1);
            uint64_t value = exp_is_code[i] ? text_va + g_cf.cores[exp_core[i]].jit_offset
                                            : data_va + g_cf.globals[exp_global[i]].data_off;
            ex_put64(se + 8, value);
        }
    }
    for (uint32_t i = 0; i < ntls_imports; i++) {
        uint8_t *se = file + dynsym_off + (1u + nimports + nexports + i) * 24u;
        ex_put32(se, tls_name_off[i]);
        se[4] = 0x16; /* STB_GLOBAL | STT_TLS */
        ex_put16(se + 6, 0);
        ex_put64(se + 8, 0);
        ex_put64(se + 16, 0);
    }
    for (uint32_t i = 0; i < ntls_locals; i++) {
        uint32_t gid = local_gids[i];
        uint8_t *se = file + dynsym_off + (tls_local_base + i) * 24u;
        ex_put32(se, local_name_off[i]);
        se[4] = 0x06; /* STB_LOCAL | STT_TLS */
        ex_put16(se + 6, 1);
        ex_put64(se + 8, ex_tls_final_off(&tls, gid));
        ex_put64(se + 16, g_cf.globals[gid].byte_size);
    }
    /* SysV hash over imports + exports + TLS imports. */
    uint32_t *buckets = calloc(nbucket, 4), *chains = calloc(nsyms, 4);
    if (!buckets || !chains) cf_die(0, "out of memory");
    for (uint32_t idx = 1; idx <= nglobal_syms; idx++) {
        const char *nm = idx <= nimports ? imports[idx - 1].name
            : idx <= nimports + nexports ? exp_name[idx - 1 - nimports]
            : tls_imports[idx - 1 - nimports - nexports].name;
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
    ex_put32(file + hash_off, nbucket); ex_put32(file + hash_off + 4, nsyms);
    for (uint32_t i = 0; i < nbucket; i++) ex_put32(file + hash_off + 8 + i * 4, buckets[i]);
    for (uint32_t i = 0; i < nsyms; i++)
        ex_put32(file + hash_off + 8 + nbucket * 4 + i * 4, chains[i]);
    free(buckets); free(chains);
    /* Relocations: GLOB_DAT for GOT slots, RELATIVE/GLOB_DAT for pointers. */
    uint32_t rpos = 0;
    for (uint32_t i = 0; i < nimports; i++, rpos++) {
        uint8_t *re = file + rela_off + rpos * 24u;
        ex_put64(re, got_va + i * 8u);
        ex_put64(re + 8, ((uint64_t)(i + 1) << 32) | 6u); /* GLOB_DAT */
    }
    for (uint32_t i = 0; i < ntls_refs; i++) {
        const ExTlsRef *r = &tls_refs[i];
        if (!r->is_leader) continue;
        if (r->dynamic == 1) {
            uint8_t *re = file + rela_off + rpos * 24u;
            ex_put64(re, got_va + r->got_off);
            ex_put64(re + 8, ((uint64_t)r->sym_idx << 32) | R_X86_64_DTPMOD64);
            ex_put64(re + 16, 0);
            rpos++;
            re = file + rela_off + rpos * 24u;
            ex_put64(re, got_va + r->got_off + 8u);
            ex_put64(re + 8, ((uint64_t)r->sym_idx << 32) | R_X86_64_DTPOFF64);
            ex_put64(re + 16, 0);
            rpos++;
            continue;
        }
        if (r->dynamic == 2) {
            uint8_t *re = file + rela_off + rpos * 24u;
            ex_put64(re, got_va + r->got_off);
            ex_put64(re + 8, ((uint64_t)r->sym_idx << 32) | R_X86_64_TLSDESC);
            ex_put64(re + 16, 0);
            rpos++;
            continue;
        }
        uint8_t *re = file + rela_off + rpos * 24u;
        ex_put64(re, got_va + r->got_off);
        ex_put64(re + 8, ((uint64_t)r->sym_idx << 32) | EX_R_X86_64_TPOFF64);
        ex_put64(re + 16, (uint64_t)r->addend);
        rpos++;
    }
    for (uint32_t i = 0; i < xd.nptr; i++) {
        const GlobalInit *init = xd.ptrs[i].init;
        uint64_t loc = data_va + xd.ptrs[i].loc;
        if (init->sym_kind == INIT_EXTERN) {
            uint32_t eid = init->sym_id;
            uint32_t symidx = 1u + ext_imp_index[eid];
            uint8_t *re = file + rela_off + rpos * 24u;
            ex_put64(re, loc);
            ex_put64(re + 8, ((uint64_t)symidx << 32) | 6u);
            ex_put64(re + 16, (uint64_t)init->val);
            rpos++;
            continue;
        }
        uint64_t target = 0;
        switch (init->sym_kind) {
        case INIT_CORE: {
            uint32_t id = init->sym_id;
            if (id < g_cf.core_count && g_cf.cores[id].is_defined)
                target = text_va + g_cf.cores[id].jit_offset;
            break;
        }
        case INIT_GLOBAL: {
            uint32_t id = init->sym_id;
            uint32_t def = id < g_cf.global_count ? cf_global_definition(id) : id;
            target = data_va + g_cf.globals[def].data_off;
            break;
        }
        case INIT_STRING:
            target = const_va;
            break;
        case INIT_LABEL:
            target = text_va + cf_x64_label_offset(init->sym_id);
            break;
        default:
            break;
        }
        target += (uint64_t)init->val;
        uint8_t *re = file + rela_off + rpos * 24u;
        ex_put64(re, loc);
        ex_put64(re + 8, 8u); /* R_X86_64_RELATIVE */
        ex_put64(re + 16, target);
        rpos++;
    }
    for (uint32_t i = 0; i < tls.nptr; i++, rpos++) {
        const ExTlsPtr *p = &tls.ptrs[i];
        uint64_t target = ex_tls_pointer_value(p, text_va, data_va, const_va);
        uint8_t *re = file + rela_off + rpos * 24u;
        ex_put64(re, tls_va + p->off);
        ex_put64(re + 8, 8u); /* R_X86_64_RELATIVE */
        ex_put64(re + 16, target);
    }
    /* Dynamic table. */
    uint8_t *dyn = file + data_off + dynamic_rel;
    uint64_t dv[14][2];
    unsigned di = 0;
    dv[di][0] = 1; dv[di++][1] = needed_off;
    if (add_libm) { dv[di][0] = 1; dv[di++][1] = libm_needed_off; }
    dv[di][0] = 14; dv[di++][1] = soname_off;
    dv[di][0] = 4; dv[di++][1] = hash_va;
    dv[di][0] = 5; dv[di++][1] = dynstr_va;
    dv[di][0] = 6; dv[di++][1] = dynsym_va;
    dv[di][0] = 10; dv[di++][1] = dynstr_len;
    dv[di][0] = 11; dv[di++][1] = 24;
    dv[di][0] = 7; dv[di++][1] = rela_va;
    dv[di][0] = 8; dv[di++][1] = rela_size;
    dv[di][0] = 9; dv[di++][1] = 24;
    if (needs_static_tls) { dv[di][0] = 30; dv[di++][1] = 0x10; } /* DF_STATIC_TLS */
    dv[di][0] = 0; dv[di++][1] = 0;
    for (unsigned i = 0; i < di; i++) {
        ex_put64(dyn + i * 16, dv[i][0]);
        ex_put64(dyn + i * 16 + 8, dv[i][1]);
    }
    ex_phdr(file + 64 + 0 * 56, 1, 5, 0, 0, rx_end, ex_align(rx_end, EX_PAGE), EX_PAGE);
    ex_phdr(file + 64 + 1 * 56, 1, 6, data_off, rw_va, rw_file_size, rw_memsz, EX_PAGE);
    ex_phdr(file + 64 + 2 * 56, 2, 6, data_off + dynamic_rel, dynamic_va,
            dynamic_size, dynamic_size, 8);
    ex_phdr(file + 64 + 3 * 56, 0x6474e551u, 6, 0, 0, 0, 0, 16);
    if (has_tls)
        ex_phdr(file + 64 + 4 * 56, 7, 4, data_off + tls_rel, tls_va,
                tls.tdata_size, tls_memsz, tls.align ? tls.align : 1);
    static const uint8_t ident[16] = { 0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    memcpy(file, ident, 16);
    file[7] = cf_elf_osabi_byte();
    ex_put16(file + 16, 3);  /* ET_DYN */
    ex_put16(file + 18, 62); /* EM_X86_64 */
    ex_put32(file + 20, 1);
    ex_put64(file + 24, 0);
    ex_put64(file + 32, 64);
    ex_put64(file + 40, 0);
    ex_put32(file + 48, 0);
    ex_put16(file + 52, 64);
    ex_put16(file + 54, 56);
    ex_put16(file + 56, (uint16_t)phnum);
    if (debug && !debug_split) {
        size_t length = (size_t)file_size;
        CfElfSectionInfo base[] = {
            {0},
            {".text", 1, 6, text_va, text_off, code_size, 16, 0, 0, 0},
            {".rodata", 1, 2, const_va, const_off, const_size, 16, 0, 0, 0},
            {".dynamic", 6, 3, dynamic_va, data_off + dynamic_rel, dynamic_size, 8, 16, 0, 0},
            {".got", 1, 3, got_va, data_off, got_size, 8, 0, 0, 0},
            {".data", 1, 3, data_va, data_off + data_rel, data_size, 8, 0, 0, 0},
        };
        uint64_t shoff = 0;
        uint16_t shnum = 0, shstr = 0;
        cf_dwarf_elf_append(&dw, &file, &length, base, sizeof(base) / sizeof(base[0]),
                            true, false, &shoff, &shnum, &shstr);
        file_size = length;
        ex_put64(file + 40, shoff);
        ex_put16(file + 58, 64);
        ex_put16(file + 60, shnum);
        ex_put16(file + 62, shstr);
    }
    FILE *out = fopen(path, "wb");
    bool ok = out && fwrite(file, 1, (size_t)file_size, out) == (size_t)file_size;
    if (out && fclose(out) != 0) ok = false;
    if (ok && debug_split)
        ok = cf_dwarf_elf_companion(dpath, &dw, true, false, 62, 3, text_va, code_size) == 0;
    if (debug) cf_dwarf_free(&dw);
    free(file); free(dynstr); free(imp_name_off); free(exp_name_off);
    free(imports); free(ext_import); free(ext_imp_index);
    free(exp_name); free(exp_is_code); free(exp_is_tls); free(exp_core); free(exp_global);
    free(tls_imports); free(tls_refs); free(tls_name_off); free(local_name_off);
    free(gid_dynsym); free(local_gids);
    ex_tls_free(&tls);
    free(xd.data); free(xd.ptrs);
    if (!ok) {
        fprintf(stderr, "cfabric: cannot write '%s'\n", path);
        return 1;
    }
    return 0;
}
