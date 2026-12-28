/* Windows IA-32 PE32 images and COFF relocatable objects.
 *
 * The IA-32 backend emits cdecl machine code and records fixups through
 * cf_x86_fixup_*().  This module snapshots each translation unit (code, data,
 * strings, fixups and symbol definitions), merges snapshots for --link, and
 * emits either a PE32 executable/DLL or an i386 COFF object. */
#include "cfabric_ir.h"
#include "policy.h"
#include "arch/object.h"
#include "frontend/frontend.h"
#include "util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define X86_PE_SECTION    0x1000u
#define X86_PE_FILE_ALIGN 0x200u
#define X86_PE_HEADERS    0x400u
#define X86_PE_BASE       0x00400000ULL
#define X86_PE_MAX_IMPORTS 512u
#define X86_PE_MAX_DLLS   16u

enum {
    XF_IMG_REL_CODE, XF_IMG_ABS_CODE, XF_IMG_ABS_DATA, XF_IMG_ABS_STRING,
    XF_IMG_REL_EXT, XF_IMG_ABS_EXT, XF_IMG_ABS_TLS, XF_IMG_TLS_INDEX
};

typedef struct {
    uint32_t off;        /* code offset in merged code */
    uint8_t  kind;
    uint8_t  is_var, weak, literal;
    uint32_t target;     /* resolved code/data/string offset or import index */
    int64_t  addend;
    char    *name;       /* external symbol name when applicable */
} X86FixRec;

typedef struct {
    uint32_t off;        /* data offset in merged data */
    uint8_t  space;      /* 0 code, 1 data, 2 string, 3 extern */
    uint8_t  width;
    uint8_t  init_kind;
    uint8_t  is_var, weak, literal;
    uint32_t target;     /* init id or resolved offset or import index */
    int64_t  addend;
    char    *name;
} X86PtrRec;

typedef struct {
    char    *name;
    uint8_t  is_code;
    uint8_t  is_static;
    uint8_t  is_export;
    uint8_t  is_tls, tls_protected;
    uint8_t  rank; /* weak, tentative, strong */
    uint32_t size;
    uint32_t offset;     /* code or data offset in merged buffers */
    uint32_t tls_slot;   /* GOT word index, UINT32_MAX when unused */
} X86Sym;

typedef struct {
    uint8_t *code; uint32_t code_len, code_cap;
    uint8_t *data; uint32_t data_len, data_cap;
    uint8_t *tls;  uint32_t tls_size;
    uint8_t *str;  uint32_t str_len,  str_cap;
    X86FixRec *fix; uint32_t nfix, fix_cap;
    X86PtrRec *ptr; uint32_t nptr, ptr_cap;
    X86Sym *sym; uint32_t nsym, sym_cap;
    uint32_t *inits; uint32_t ninits, init_cap;
    uint32_t main_off;
    bool has_main;
} X86Agg;

static void *xgrow(void *p, uint32_t *cap, uint32_t need, size_t item) {
    if (need <= *cap) return p;
    uint32_t n = *cap ? *cap : 16;
    while (n < need) n *= 2;
    void *q = realloc(p, (size_t)n * item);
    if (!q) cf_die(0, "cannot allocate Windows x86 image buffer");
    *cap = n;
    return q;
}

static uint32_t xg_append(uint8_t **buf, uint32_t *len, uint32_t *cap,
                          const void *src, uint32_t n) {
    *buf = xgrow(*buf, cap, *len + n, 1);
    uint32_t at = *len;
    if (n) memcpy(*buf + at, src, n);
    *len += n;
    return at;
}

static uint32_t xg_align(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }
static void xg_put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void xg_put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void xg_put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static const char *xg_base_name(const char *name) {
    if (name && name[0] == '_' && name[1] && name[1] != '_') return name + 1;
    return name;
}

static const char *xg_export_name(const char *name, char *buf, size_t cap) {
    if (!strcmp(name, "stat")) return "_stat64";
    if (!strcmp(name, "fstat")) return "_fstat64";
    if (!strcmp(name, "lstat")) return "_stat64";
    if (!strcmp(name, "mkdir")) return "_mkdir";
    if (!strcmp(name, "chmod")) return "_chmod";
    if (!strcmp(name, "unlink")) return "_unlink";
    if (!strcmp(name, "strdup")) return "_strdup";
    if (!strcmp(name, "gmtime_s")) return "_gmtime64_s";
    if (!strcmp(name, "localtime_s")) return "_localtime64_s";
    if (!strcmp(name, "strcasecmp")) return "_stricmp";
    if (!strcmp(name, "strncasecmp")) return "_strnicmp";
    if (!strcmp(name, "errno")) return "_errno";
    (void)buf; (void)cap;
    return name;
}

static bool win_kernel32_export(const char *export_name) {
    static const char *const names[] = {
        "ExitProcess",
        "GetCurrentProcess",
        "LoadLibraryA",
        "LoadLibraryW",
        "LoadLibraryExA",
        "FreeLibrary",
        "GetProcAddress",
        "GetModuleHandleA",
        "GetModuleHandleW",
        "GetCommandLineA",
        "GetCommandLineW",
        "GetStdHandle",
        "SetStdHandle",
        "WriteFile",
        "ReadFile",
        "GetFileType",
        "Sleep",
        "GetLastError",
        "SetLastError",
        "VirtualAlloc",
        "VirtualFree",
        "VirtualProtect",
        "VirtualQuery",
        "FlushInstructionCache",
        "GetFullPathNameA",
        "GetCurrentDirectoryA",
        "SetCurrentDirectoryA",
        "GetTempPathA",
        "GetFileAttributesA",
        "GetFileAttributesExA",
        "CreateFileA",
        "CreateFileW",
        "CreateDirectoryA",
        "RemoveDirectoryA",
        "DeleteFileA",
        "MoveFileExA",
        "SetHandleInformation",
        "CreateSymbolicLinkA",
        "CreateSymbolicLinkW",
        "GetFinalPathNameByHandleA",
        "GetFinalPathNameByHandleW",
        "FindFirstFileA",
        "FindNextFileA",
        "FindClose",
        "CreateProcessA",
        "CreateProcessW",
        "WaitForSingleObject",
        "WaitForMultipleObjects",
        "GetExitCodeProcess",
        "CloseHandle",
        "GetExitCodeThread",
        "CreateThread",
        "ExitThread",
        "GetCurrentThreadId",
        "GetCurrentProcessId",
        "QueryPerformanceCounter",
        "QueryPerformanceFrequency",
        "GetTickCount64",
        "GetSystemTimeAsFileTime",
        "GetSystemInfo",
        "TlsAlloc",
        "TlsFree",
        "TlsGetValue",
        "TlsSetValue",
        "InterlockedIncrement",
        "InterlockedDecrement",
        "InterlockedExchange",
        "InterlockedCompareExchange",
        "InitializeCriticalSection",
        "EnterCriticalSection",
        "LeaveCriticalSection",
        "DeleteCriticalSection",
        "GetEnvironmentStringsA",
        "GetEnvironmentStringsW",
        "FreeEnvironmentStringsA",
        "FreeEnvironmentStringsW",
        "GetModuleFileNameA",
        "LoadResource",
        "FindResource",
        "LockResource",
        "SizeofResource",
        "GetProcAddress",
        "For"
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (!strcmp(export_name, names[i])) return true;
    return false;
}

static const char *xg_dll_name(const char *export_name) {
    if (win_kernel32_export(export_name))
        return "kernel32.dll";
    if (cf_safe_getenv("CF_WIN_MSVCRT")) {
        if (!strcmp(export_name, "printf") || !strcmp(export_name, "puts") ||
            !strcmp(export_name, "putchar") || !strcmp(export_name, "getchar") ||
            !strcmp(export_name, "snprintf") || !strcmp(export_name, "sprintf") ||
            !strcmp(export_name, "atexit") ||
            !strcmp(export_name, "sscanf") || !strcmp(export_name, "fscanf") ||
            !strcmp(export_name, "scanf") ||
            !strcmp(export_name, "vsnprintf") || !strcmp(export_name, "vsprintf") ||
            !strcmp(export_name, "vprintf") || !strcmp(export_name, "time") ||
            !strcmp(export_name, "clock") || !strcmp(export_name, "difftime") ||
            !strcmp(export_name, "mktime") || !strcmp(export_name, "localtime") ||
            !strcmp(export_name, "gmtime") || !strcmp(export_name, "strftime") ||
            !strcmp(export_name, "__iob_func") ||
            !strcmp(export_name, "setjmp") ||
            !strcmp(export_name, "_setjmp") ||
            !strcmp(export_name, "_setjmpex") ||
            !strcmp(export_name, "longjmp") ||
            !strcmp(export_name, "_get_initial_narrow_environment") ||
            !strcmp(export_name, "_initialize_narrow_environment"))
            return "msvcrt.dll";
    }
    return "ucrtbase.dll";
}

/* --- Snapshot a translation unit ----------------------------------------- */
typedef struct {
    uint8_t *buf;
    uint32_t size, cap, cursor;
    uint8_t *tls;
    uint32_t tls_size, tls_cap;
    bool active;
    X86PtrRec *ptrs;
    uint32_t nptr, cap_ptr;
} X86DataBuild;

static void xd_need(X86DataBuild *d, uint32_t limit) {
    if (limit <= d->size) return;
    d->buf = realloc(d->buf, limit ? limit : 1);
    if (!d->buf) cf_die(0, "cannot allocate Windows x86 data");
    memset(d->buf + d->size, 0, limit - d->size);
    d->size = limit;
}

static void xd_tls_need(X86DataBuild *d, uint32_t limit) {
    if (limit <= d->tls_cap) return;
    uint32_t cap = d->tls_cap ? d->tls_cap : 64;
    while (cap < limit) cap *= 2;
    uint8_t *p = realloc(d->tls, cap);
    if (!p) cf_die(0, "cannot allocate IA-32 TLS template");
    memset(p + d->tls_cap, 0, cap - d->tls_cap);
    d->tls = p; d->tls_cap = cap;
}
static void xd_begin(void *ctx, const GlobalVar *var, bool initialized) {
    X86DataBuild *d = ctx;
    (void)initialized;
    d->cursor = var->data_off;
    d->active = var->thread_local;
    if (d->active) {
        xd_tls_need(d, d->cursor);
        if (d->cursor > d->tls_size) d->tls_size = d->cursor;
    } else xd_need(d, d->cursor);
}
static void xd_zeros(void *ctx, uint32_t count) {
    X86DataBuild *d = ctx;
    if (d->active) {
        xd_tls_need(d, d->cursor + count);
        if (d->cursor + count > d->tls_size) d->tls_size = d->cursor + count;
        memset(d->tls + d->cursor, 0, count);
    } else xd_need(d, d->cursor + count);
    d->cursor += count;
}
static void xd_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    X86DataBuild *d = ctx;
    if (d->active) {
        xd_tls_need(d, d->cursor + count);
        if (bytes) memcpy(d->tls + d->cursor, bytes, count);
        else memset(d->tls + d->cursor, 0, count);
        if (d->cursor + count > d->tls_size) d->tls_size = d->cursor + count;
    } else {
        xd_need(d, d->cursor + count);
        if (bytes) memcpy(d->buf + d->cursor, bytes, count);
    }
    d->cursor += count;
}
static void xd_pointer(void *ctx, const GlobalInit *init) {
    X86DataBuild *d = ctx;
    if (d->active) cf_die(0, "pointer initializers in IA-32 TLS variables are not supported yet");
    uint32_t width = cf_mem_width(init->mem_kind);
    xd_need(d, d->cursor + width);
    d->ptrs = xgrow(d->ptrs, &d->cap_ptr, d->nptr + 1, sizeof(*d->ptrs));
    d->ptrs[d->nptr++] = (X86PtrRec){d->cursor, 0, (uint8_t)width,
                                     (uint8_t)init->sym_kind, 0, 0, 0, init->sym_id,
                                     init->val, NULL};
    d->cursor += width;
}
static void xd_static_bss(void *ctx, uint32_t size) {
    X86DataBuild *d = ctx;
    (void)size; (void)d;
}
static const CfObjectGlobals xg_data_writer = {
    xd_begin, xd_zeros, xd_bytes, xd_pointer, NULL, xd_static_bss
};

static const char *xg_extern_name(const ExternFn *ef) {
    return ef->asm_label ? g_cf.str_pool + ef->asm_label - 1 : ef->name;
}

static char *xg_strdup(const char *s) {
    size_t n = strlen(s ? s : "") + 1;
    char *r = malloc(n);
    if (!r) cf_die(0, "out of memory");
    memcpy(r, s ? s : "", n);
    return r;
}

static int xg_snapshot_unit(X86Agg *agg) {
    /* Run object initialization data through the same serializer as the ELF
     * object writer so pointer initializers become explicit relocations. */
    X86DataBuild xd = {0};
    xd_need(&xd, g_cf.data_used);
    if (!cf_object_write_globals(&xd, &xg_data_writer)) {
        free(xd.buf); free(xd.ptrs);
        return 1;
    }
    uint32_t code_base = xg_append(&agg->code, &agg->code_len, &agg->code_cap,
                                   g_cf.jit_buf, g_cf.jit_len);
    uint32_t str_base = xg_append(&agg->str, &agg->str_len, &agg->str_cap,
                                  g_cf.str_pool, g_cf.str_used);
    uint32_t data_base = xg_append(&agg->data, &agg->data_len, &agg->data_cap,
                                   xd.buf, xd.size);

    uint32_t first_fix = agg->nfix;
    /* Snapshot fixups. Intra-core label branches were already patched in the
     * backend copy, so they need no relocation record. */
    for (uint32_t i = 0; i < cf_x86_fixup_count(); i++) {
        uint32_t off, kind, target;
        cf_x86_fixup_get(i, &off, &kind, &target);
        if (kind == CF_X86_FIX_LBL_REL32) continue;
        X86FixRec rec;
        memset(&rec, 0, sizeof(rec));
        rec.off = code_base + off;
        rec.addend = cf_x86_fixup_addend(i);
        switch (kind) {
        case CF_X86_FIX_CORE_REL32:
            rec.kind = XF_IMG_REL_CODE;
            rec.target = code_base + g_cf.cores[target].jit_offset;
            break;
        case CF_X86_FIX_ABS_CORE:
            rec.kind = XF_IMG_ABS_CODE;
            rec.target = code_base + g_cf.cores[target].jit_offset;
            break;
        case CF_X86_FIX_ABS_DATA:
            rec.kind = XF_IMG_ABS_DATA;
            rec.target = data_base + target;
            break;
        case CF_X86_FIX_ABS_STRING:
            rec.kind = XF_IMG_ABS_STRING;
            rec.target = str_base + target;
            break;
        case CF_X86_FIX_LBL_ABS32:
            rec.kind = XF_IMG_ABS_CODE;
            rec.target = code_base + cf_x86_label_offset(target);
            break;
        case CF_X86_FIX_TLS_INDEX:
            rec.kind = XF_IMG_TLS_INDEX;
            break;
        case CF_X86_FIX_ABS_TLS:
            rec.kind = XF_IMG_ABS_TLS;
            rec.target = target;
            break;
        case CF_X86_FIX_EXTERN_REL32:
        case CF_X86_FIX_ABS_EXTERN: {
            if (target >= g_cf.extern_count) {
                free(xd.buf); free(xd.ptrs); return 1;
            }
            const ExternFn *ef = &g_cf.externs[target];
            rec.kind = kind == CF_X86_FIX_EXTERN_REL32 ? XF_IMG_REL_EXT : XF_IMG_ABS_EXT;
            rec.name = xg_strdup(xg_extern_name(ef));
            rec.literal = ef->asm_label != 0;
            rec.weak = ef->weak || ef->weak_undefined;
            rec.is_var = ef->is_var ? 1 : 0;
            break;
        }
        default:
            free(xd.buf); free(xd.ptrs); return 1;
        }
        agg->fix = xgrow(agg->fix, &agg->fix_cap, agg->nfix + 1, sizeof(*agg->fix));
        agg->fix[agg->nfix++] = rec;
    }

    /* Snapshot pointer initializers. */
    for (uint32_t i = 0; i < xd.nptr; i++) {
        X86PtrRec rec = xd.ptrs[i];
        rec.off += data_base;
        switch (rec.init_kind) {
        case INIT_CORE:
            rec.space = 0; /* code */
            rec.target = code_base + g_cf.cores[rec.target].jit_offset;
            rec.addend = rec.addend;
            break;
        case INIT_GLOBAL: {
            uint32_t id = cf_global_definition(rec.target);
            rec.space = 1;
            rec.target = data_base + g_cf.globals[id].data_off;
            break;
        }
        case INIT_LABEL:
            rec.space = 0;
            rec.target = code_base + cf_x86_label_offset(rec.target);
            break;
        case INIT_STRING:
            rec.space = 2;
            rec.target = str_base + (uint32_t)rec.addend;
            rec.addend = 0;
            break;
        case INIT_EXTERN: {
            uint32_t id = rec.target;
            if (id >= g_cf.extern_count) {
                free(xd.buf); free(xd.ptrs); return 1;
            }
            const ExternFn *ef = &g_cf.externs[id];
            rec.space = 3;
            rec.name = xg_strdup(xg_extern_name(ef));
            rec.literal = ef->asm_label != 0;
            rec.weak = ef->weak || ef->weak_undefined;
            rec.is_var = ef->is_var ? 1 : 0;
            break;
        }
        default: break;
        }
        agg->ptr = xgrow(agg->ptr, &agg->ptr_cap, agg->nptr + 1, sizeof(*agg->ptr));
        agg->ptr[agg->nptr++] = rec;
    }
    uint32_t tls_size = xd.tls_size;
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        const GlobalVar *var = &g_cf.globals[i];
        if (!var->replacement && var->thread_local && var->data_off + var->byte_size > tls_size)
            tls_size = var->data_off + var->byte_size;
    }
    uint32_t tls_base = xg_align(agg->tls_size, 16);
    if (tls_size) {
        uint32_t cap = tls_base + tls_size;
        uint8_t *t = realloc(agg->tls, cap);
        if (!t) cf_die(0, "cannot allocate IA-32 TLS template");
        agg->tls = t;
        memset(agg->tls + agg->tls_size, 0, cap - agg->tls_size);
        if (xd.tls && xd.tls_size)
            memcpy(agg->tls + tls_base, xd.tls, xd.tls_size < tls_size ? xd.tls_size : tls_size);
        agg->tls_size = cap;
    }
    free(xd.tls); free(xd.buf); free(xd.ptrs);

    /* Snapshot symbols. */
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (!core->is_defined || !cf_core_has_body(core)) continue;
        X86Sym sym = {0};
        if (!core->is_static) sym.name = xg_strdup(core->name);
        else {
            char local[48];
            snprintf(local, sizeof(local), "cf.local.fn.%u", i);
            sym.name = xg_strdup(local);
        }
        sym.is_code = 1;
        sym.rank = core->weak ? 0 : 2;
        sym.is_static = core->is_static ? 1 : 0;
        sym.is_export = (!core->is_static && strstr(sym.name, "__cf_") == NULL) ? 1 : 0;
        if (!cf_target_windows() && (core->visibility == VIS_HIDDEN || core->visibility == VIS_INTERNAL))
            sym.is_export = 0;
        sym.offset = code_base + core->jit_offset;
        agg->sym = xgrow(agg->sym, &agg->sym_cap, agg->nsym + 1, sizeof(*agg->sym));
        agg->sym[agg->nsym++] = sym;
        if ((int)g_cf.main_core_id == (int)i) {
            agg->main_off = sym.offset;
            agg->has_main = true;
        }
        if ((int)g_cf.init_core_id == (int)i) {
            agg->inits = xgrow(agg->inits, &agg->init_cap, agg->ninits + 1, sizeof(*agg->inits));
            agg->inits[agg->ninits++] = sym.offset;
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
        X86Sym sym = {0};
        if (!var->is_static) sym.name = xg_strdup(var->name);
        else {
            char local[48];
            snprintf(local, sizeof(local), "cf.local.data.%u", i);
            sym.name = xg_strdup(local);
        }
        sym.is_code = 0;
        sym.rank = var->weak ? 0 : var->has_init ? 2 : 1;
        sym.size = var->byte_size;
        sym.is_static = var->is_static ? 1 : 0;
        sym.is_export = (!var->is_static && strstr(sym.name, "__cf_") == NULL) ? 1 : 0;
        sym.is_tls = var->thread_local ? 1 : 0;
        sym.tls_protected = sym.is_tls && var->visibility == VIS_PROTECTED;
        if (!cf_target_windows() &&
            (var->visibility == VIS_HIDDEN || var->visibility == VIS_INTERNAL))
            sym.is_export = 0;
        sym.offset = var->thread_local ? tls_base + var->data_off : data_base + var->data_off;
        agg->sym = xgrow(agg->sym, &agg->sym_cap, agg->nsym + 1, sizeof(*agg->sym));
        agg->sym[agg->nsym++] = sym;
    }
    for (uint32_t i = first_fix; i < agg->nfix; i++)
        if (agg->fix[i].kind == XF_IMG_ABS_TLS)
            agg->fix[i].target = global_sym[cf_global_definition(agg->fix[i].target)];
    free(global_sym);
    return 0;
}

static int xg_lookup(const X86Agg *agg, const char *name) {
    for (uint32_t i = 0; i < agg->nsym; i++)
        if (!agg->sym[i].is_static && !strcmp(agg->sym[i].name, name)) return (int)i;
    return -1;
}

/* Resolve definitions before either image writer processes externs. Local
 * calls and address constants already carry offsets, so redirect those too. */
static int xg_select_definitions(X86Agg *agg) {
    for (uint32_t i = 0; i < agg->nsym; i++) {
        X86Sym *s = &agg->sym[i];
        if (s->is_static) continue;
        int other = xg_lookup(agg, s->name);
        if (other == (int)i) continue;
        X86Sym *prev = &agg->sym[other];
        if (prev->is_code != s->is_code || prev->is_tls != s->is_tls ||
            (prev->rank == 2 && s->rank == 2)) {
            fprintf(stderr, "cfabric: duplicate definition of '%s'\n", s->name);
            return 1;
        }
        bool replace = s->rank > prev->rank ||
                       (s->rank == 1 && prev->rank == 1 && s->size > prev->size);
        uint32_t loser = replace ? (uint32_t)other : i;
        uint32_t winner = replace ? i : (uint32_t)other;
        X86Sym *from = &agg->sym[loser], *to = &agg->sym[winner];
        from->is_static = 1;
        from->is_export = 0;
        if (from->is_code && agg->has_main && agg->main_off == from->offset)
            agg->main_off = to->offset;
        for (uint32_t j = 0; j < agg->nfix; j++) {
            X86FixRec *f = &agg->fix[j];
            if (from->is_tls) {
                if (f->kind == XF_IMG_ABS_TLS && f->target == loser) f->target = winner;
            } else if (from->is_code) {
                if ((f->kind == XF_IMG_REL_CODE || f->kind == XF_IMG_ABS_CODE) &&
                    f->target == from->offset) f->target = to->offset;
            } else if (f->kind == XF_IMG_ABS_DATA && f->target - from->offset < from->size) {
                f->target = to->offset + (f->target - from->offset);
            }
        }
        for (uint32_t j = 0; j < agg->nptr; j++) {
            X86PtrRec *p = &agg->ptr[j];
            if (!from->is_tls && p->space == (from->is_code ? 0 : 1) && p->target == from->offset)
                p->target = to->offset;
        }
    }
    return 0;
}

/* --- PE32 images --------------------------------------------------------- */
typedef struct {
    char name[CF_IDENT_SIZE];
    const char *dll;
    uint8_t is_var;
    uint32_t thunk_off, iat_off, ilt_off, hint_off;
} X86PeImport;

typedef struct {
    X86PeImport imports[X86_PE_MAX_IMPORTS];
    uint32_t count;
} X86ImportSet;

static int xg_imp_find(const X86ImportSet *im, const char *name) {
    for (uint32_t i = 0; i < im->count; i++)
        if (!strcmp(im->imports[i].name, name)) return (int)i;
    return -1;
}

static uint32_t xg_imp_add(X86ImportSet *im, const char *src, bool is_var) {
    const char *base = xg_base_name(src);
    char buf[CF_IDENT_SIZE];
    const char *name = xg_export_name(base, buf, sizeof(buf));
    int e = xg_imp_find(im, name);
    if (e >= 0) return (uint32_t)e;
    if (im->count >= X86_PE_MAX_IMPORTS) cf_die(0, "too many Windows x86 imports");
    uint32_t id = im->count++;
    memset(&im->imports[id], 0, sizeof(im->imports[id]));
    snprintf(im->imports[id].name, sizeof(im->imports[id].name), "%s", name);
    im->imports[id].dll = xg_dll_name(name);
    im->imports[id].is_var = is_var ? 1 : 0;
    return id;
}

typedef struct { char name[CF_IDENT_SIZE]; uint32_t is_code, offset, sym; } X86Export;

static int xg_export_cmp(const void *a, const void *b) {
    return strcmp(((const X86Export *)a)->name, ((const X86Export *)b)->name);
}

typedef struct { uint32_t rva; } X86RelLoc;

static int xg_loc_cmp(const void *a, const void *b) {
    uint32_t x = ((const X86RelLoc *)a)->rva, y = ((const X86RelLoc *)b)->rva;
    return (x > y) - (x < y);
}

static uint8_t *xg_base_relocs(X86RelLoc *locs, uint32_t n, uint32_t *out_size) {
    if (!n) { *out_size = 0; return NULL; }
    qsort(locs, n, sizeof(*locs), xg_loc_cmp);
    uint32_t pages = 0;
    for (uint32_t i = 0; i < n; ) {
        uint32_t page = locs[i].rva >> 12, j = i;
        while (j < n && (locs[j].rva >> 12) == page) j++;
        pages += 8u + xg_align((j - i) * 2u, 4u);
        i = j;
    }
    uint8_t *buf = calloc(1, pages);
    if (!buf) cf_die(0, "cannot allocate x86 base relocations");
    uint32_t pos = 0;
    for (uint32_t i = 0; i < n; ) {
        uint32_t page = locs[i].rva >> 12, j = i;
        while (j < n && (locs[j].rva >> 12) == page) j++;
        uint32_t entries = j - i;
        uint32_t block = 8u + xg_align(entries * 2u, 4u);
        xg_put32(buf + pos, page << 12);
        xg_put32(buf + pos + 4, block);
        for (uint32_t k = 0; k < entries; k++)
            xg_put16(buf + pos + 8 + k * 2,
                      (uint16_t)((3u << 12) | (locs[i + k].rva & 0xfffu)));
        pos += block;
        i = j;
    }
    *out_size = pages;
    return buf;
}

static void xg_section_hdr(uint8_t *p, const char *name, uint32_t vsize, uint32_t rva,
                           uint32_t raw_size, uint32_t raw_off, uint32_t flags) {
    memset(p, 0, 40);
    size_t n = strlen(name);
    memcpy(p, name, n > 8 ? 8 : n);
    xg_put32(p + 8, vsize);
    xg_put32(p + 12, rva);
    xg_put32(p + 16, raw_size);
    xg_put32(p + 20, raw_off);
    xg_put32(p + 36, flags);
}

static void xg_pad_write(FILE *f, const uint8_t *data, uint32_t size, uint32_t raw) {
    if (size && fwrite(data, 1, size, f) != size)
        cf_die(0, "short write to Windows x86 image");
    cf_write_zeros(f, raw - size);
}

static int xg_write_pe(X86Agg *agg, const char *path, bool dll) {
    if (!dll && !agg->has_main) {
        fprintf(stderr, "cfabric: --exe requires main()\n");
        return 1;
    }
    X86ImportSet im = {0};
    int exit_imp = -1;

    /* Resolve external references. */
    for (uint32_t i = 0; i < agg->nfix; i++) {
        X86FixRec *f = &agg->fix[i];
        if (f->kind != XF_IMG_REL_EXT && f->kind != XF_IMG_ABS_EXT) continue;
        int sid = xg_lookup(agg, f->name);
        if (sid >= 0) {
            f->target = agg->sym[sid].offset;
            f->is_var = (uint8_t)!agg->sym[sid].is_code;
            if (f->kind == XF_IMG_ABS_EXT)
                f->kind = agg->sym[sid].is_code ? XF_IMG_ABS_CODE : XF_IMG_ABS_DATA;
            else
                f->kind = XF_IMG_REL_CODE;
        } else {
            if (f->is_var) {
                fprintf(stderr, "cfabric: imported data symbol '%s' is not supported in IA-32 PE\n",
                        f->name);
                return 1;
            }
            f->target = xg_imp_add(&im, f->name, false);
        }
    }
    for (uint32_t i = 0; i < agg->nptr; i++) {
        X86PtrRec *p = &agg->ptr[i];
        if (p->space != 3) continue;
        int sid = xg_lookup(agg, p->name);
        if (sid >= 0) {
            p->space = agg->sym[sid].is_code ? 0 : 1;
            p->target = agg->sym[sid].offset;
        } else {
            if (p->is_var) {
                fprintf(stderr, "cfabric: imported data pointer '%s' is not supported in IA-32 PE\n",
                        p->name);
                return 1;
            }
            p->target = xg_imp_add(&im, p->name, false);
        }
    }
    if (!dll) exit_imp = (int)xg_imp_add(&im, "ExitProcess", false);

    const char *dll_names[X86_PE_MAX_DLLS] = {0};
    uint32_t dll_count = 0;
    for (uint32_t i = 0; i < im.count; i++) {
        bool seen = false;
        for (uint32_t d = 0; d < dll_count; d++)
            if (!strcmp(dll_names[d], im.imports[i].dll)) seen = true;
        if (!seen) {
            if (dll_count >= X86_PE_MAX_DLLS) cf_die(0, "too many DLLs");
            dll_names[dll_count++] = im.imports[i].dll;
        }
    }

    /* Exports. */
    X86Export *exports = NULL;
    uint32_t nexp = 0;
    if (dll) {
        exports = calloc((agg->nsym ? agg->nsym : 1) + 1, sizeof(*exports));
        if (!exports) cf_die(0, "out of memory");
        for (uint32_t i = 0; i < agg->nsym; i++) {
            if (!agg->sym[i].is_export || agg->sym[i].is_static || agg->sym[i].is_tls) continue;
            const char *name = agg->sym[i].name;
            if (!strncmp(name, "cf.", 3) || !strncmp(name, ".L", 2)) continue;
            if (name[0] == '_' && name[1] == '_' && !strncmp(name, "__cf_", 5)) continue;
            bool dup = false;
            for (uint32_t j = 0; j < nexp; j++)
                if (!strcmp(exports[j].name, name)) dup = true;
            if (dup) continue;
            snprintf(exports[nexp].name, sizeof(exports[nexp].name), "%s", name);
            exports[nexp].is_code = agg->sym[i].is_code;
            exports[nexp].offset = agg->sym[i].offset;
            nexp++;
        }
        qsort(exports, nexp, sizeof(*exports), xg_export_cmp);
    }

    bool has_tls = agg->tls_size != 0;

    /* Layout .text. */
    uint32_t code_size = xg_align(agg->code_len, 16u);
    uint32_t thunk_off = code_size;
    uint32_t thunk_size = im.count * 6u; /* ff 25 abs32 */
    uint32_t entry_off = xg_align(thunk_off + thunk_size, 16u);
    uint32_t entry_size = xg_align(32u + agg->ninits * 5u, 16u);
    if (entry_size < 32u) entry_size = 32u;
    uint32_t text_size = xg_align(entry_off + entry_size, 16u);

    /* Layout .rdata. */
    uint32_t rdata_off = 0;
    uint32_t const_off = 0, const_size = agg->str_len;
    rdata_off = xg_align(const_size, 4u);
    uint32_t dll_name_off[X86_PE_MAX_DLLS] = {0};
    for (uint32_t d = 0; d < dll_count; d++) {
        dll_name_off[d] = rdata_off;
        rdata_off += (uint32_t)strlen(dll_names[d]) + 1u;
        rdata_off = xg_align(rdata_off, 4u);
    }
    for (uint32_t i = 0; i < im.count; i++) {
        im.imports[i].hint_off = rdata_off;
        rdata_off += 2u + (uint32_t)strlen(im.imports[i].name) + 1u;
        rdata_off = xg_align(rdata_off, 2u);
    }
    rdata_off = xg_align(rdata_off, 4u);
    for (uint32_t d = 0; d < dll_count; d++) {
        uint32_t count = 0;
        for (uint32_t i = 0; i < im.count; i++) {
            if (strcmp(im.imports[i].dll, dll_names[d])) continue;
            im.imports[i].ilt_off = rdata_off + count * 4u;
            count++;
        }
        rdata_off += (count + 1u) * 4u;
        rdata_off = xg_align(rdata_off, 4u);
    }
    uint32_t desc_off = rdata_off;
    rdata_off += (dll_count + 1u) * 20u;
    rdata_off = xg_align(rdata_off, 4u);

    uint32_t exp_off = 0, exp_size = 0, eat_off = 0, enpt_off = 0, eot_off = 0;
    uint32_t module_name_off = 0;
    uint32_t *ename_off = NULL;
    const char *module_name = strrchr(path, '/');
    module_name = module_name ? module_name + 1 : path;
    if (dll && nexp) {
        exp_off = rdata_off;
        rdata_off += 40u;
        eat_off = rdata_off; rdata_off += nexp * 4u;
        enpt_off = rdata_off; rdata_off += nexp * 4u;
        eot_off = rdata_off; rdata_off += nexp * 2u;
        rdata_off = xg_align(rdata_off, 4u);
        module_name_off = rdata_off;
        rdata_off += (uint32_t)strlen(module_name) + 1u;
        rdata_off = xg_align(rdata_off, 4u);
        ename_off = calloc(nexp ? nexp : 1, sizeof(*ename_off));
        if (!ename_off) cf_die(0, "out of memory");
        for (uint32_t i = 0; i < nexp; i++) {
            ename_off[i] = rdata_off;
            rdata_off += (uint32_t)strlen(exports[i].name) + 1u;
            rdata_off = xg_align(rdata_off, 2u);
        }
        exp_size = rdata_off - exp_off;
    }
    uint32_t rdata_size = xg_align(rdata_off, 4u);

    /* Layout .data: globals, then per-DLL IAT (4-byte entries). */
    uint32_t data_size = agg->data_len;
    uint32_t data_off = xg_align(data_size, 4u);
    for (uint32_t d = 0; d < dll_count; d++) {
        uint32_t count = 0;
        for (uint32_t i = 0; i < im.count; i++) {
            if (strcmp(im.imports[i].dll, dll_names[d])) continue;
            im.imports[i].iat_off = data_off + count * 4u;
            count++;
        }
        data_off += (count + 1u) * 4u;
        data_off = xg_align(data_off, 4u);
    }
    uint32_t data_total = xg_align(data_off, 16u);

    uint32_t tls_raw_size = has_tls ? xg_align(agg->tls_size, 16u) : 0u;
    uint32_t tls_index_off = tls_raw_size;
    uint32_t tls_dir_off = xg_align(tls_raw_size + 4u, 4u);
    uint32_t tls_size = has_tls ? xg_align(tls_dir_off + 24u, 16u) : 0u;

    uint32_t text_rva = X86_PE_SECTION;
    uint32_t rdata_rva = xg_align(text_rva + text_size, X86_PE_SECTION);
    uint32_t data_rva = xg_align(rdata_rva + rdata_size, X86_PE_SECTION);
    uint32_t tls_rva = has_tls ? xg_align(data_rva + data_total, X86_PE_SECTION) : 0u;
    uint32_t reloc_rva = xg_align(has_tls ? tls_rva + tls_size : data_rva + data_total,
                                  X86_PE_SECTION);
    uint64_t text_va = X86_PE_BASE + text_rva;
    uint64_t rdata_va = X86_PE_BASE + rdata_rva;
    uint64_t data_va = X86_PE_BASE + data_rva;

    uint8_t *text = calloc(1, text_size ? text_size : 1);
    uint8_t *rdata = calloc(1, rdata_size ? rdata_size : 1);
    uint8_t *data = calloc(1, data_total ? data_total : 1);
    uint8_t *tls = has_tls ? calloc(1, tls_size ? tls_size : 1) : NULL;
    if (!text || !rdata || !data || (has_tls && !tls))
        cf_die(0, "cannot allocate x86 PE sections");
    if (agg->code_len) memcpy(text, agg->code, agg->code_len);
    if (const_size) memcpy(rdata + const_off, agg->str, const_size);
    if (data_size) memcpy(data, agg->data, data_size);
    if (has_tls) {
        if (agg->tls_size) memcpy(tls, agg->tls, agg->tls_size);
        xg_put32(tls + tls_index_off, 0);
        xg_put32(tls + tls_dir_off + 0, (uint32_t)(X86_PE_BASE + tls_rva));
        xg_put32(tls + tls_dir_off + 4, (uint32_t)(X86_PE_BASE + tls_rva + agg->tls_size));
        xg_put32(tls + tls_dir_off + 8, (uint32_t)(X86_PE_BASE + tls_rva + tls_index_off));
        xg_put32(tls + tls_dir_off + 12, 0);
        xg_put32(tls + tls_dir_off + 16, 0);
        xg_put32(tls + tls_dir_off + 20, 0x00500000u);
    }

    /* Base relocations are needed for DLL absolute immediates/pointers. */
    X86RelLoc *rlocs = NULL;
    uint32_t nrlocs = 0, cap_rlocs = 0;
    #define XG_ADD_RELOC(rva_) do { \
        if (dll) { \
            rlocs = xgrow(rlocs, &cap_rlocs, nrlocs + 1, sizeof(*rlocs)); \
            rlocs[nrlocs++].rva = (rva_); \
        } \
    } while (0)
    if (dll && has_tls) {
        XG_ADD_RELOC(tls_rva + tls_dir_off);
        XG_ADD_RELOC(tls_rva + tls_dir_off + 4u);
        XG_ADD_RELOC(tls_rva + tls_dir_off + 8u);
    }

    /* Import thunks: jmp dword ptr [abs IAT]. */
    for (uint32_t i = 0; i < im.count; i++) {
        im.imports[i].thunk_off = thunk_off + i * 6u;
        uint8_t *p = text + im.imports[i].thunk_off;
        p[0] = 0xFF; p[1] = 0x25;
        xg_put32(p + 2, (uint32_t)(data_va + im.imports[i].iat_off));
        XG_ADD_RELOC(text_rva + im.imports[i].thunk_off + 2u);
    }

    /* Patch code fixups. */
    for (uint32_t i = 0; i < agg->nfix; i++) {
        X86FixRec *f = &agg->fix[i];
        uint32_t target_va;
        switch (f->kind) {
        case XF_IMG_REL_CODE:
        case XF_IMG_ABS_CODE:
            target_va = (uint32_t)(text_va + f->target);
            break;
        case XF_IMG_ABS_TLS:
            /* Section-relative offset, unaffected by PE image rebasing. */
            xg_put32(text + f->off, agg->sym[f->target].offset);
            continue;
        case XF_IMG_ABS_DATA:
            target_va = (uint32_t)(data_va + f->target);
            break;
        case XF_IMG_ABS_STRING:
            target_va = (uint32_t)(rdata_va + f->target);
            break;
        case XF_IMG_REL_EXT:
        case XF_IMG_ABS_EXT:
            if ((int)f->target < 0 || f->target >= im.count) return 1;
            target_va = (uint32_t)(text_va + im.imports[f->target].thunk_off);
            break;
        case XF_IMG_TLS_INDEX:
            if (!has_tls) return 1;
            target_va = (uint32_t)(X86_PE_BASE + tls_rva + tls_index_off);
            break;
        default: continue;
        }
        if (f->kind == XF_IMG_REL_CODE || f->kind == XF_IMG_REL_EXT) {
            int32_t disp = (int32_t)(target_va - (uint32_t)(text_va + f->off + 4u));
            xg_put32(text + f->off, (uint32_t)disp);
        } else {
            xg_put32(text + f->off, target_va);
            XG_ADD_RELOC(text_rva + f->off);
        }
    }

    /* Patch data pointer relocations. */
    for (uint32_t i = 0; i < agg->nptr; i++) {
        X86PtrRec *p = &agg->ptr[i];
        uint32_t val;
        if (p->space == 0) val = (uint32_t)(text_va + p->target);
        else if (p->space == 1) val = (uint32_t)(data_va + p->target);
        else if (p->space == 2) val = (uint32_t)(rdata_va + p->target);
        else {
            if ((int)p->target < 0 || p->target >= im.count) return 1;
            val = (uint32_t)(text_va + im.imports[p->target].thunk_off);
            XG_ADD_RELOC(text_rva + im.imports[p->target].thunk_off + 2u);
        }
        val += (uint32_t)p->addend;
        if (p->off + p->width > data_total) return 1;
        if (p->width == 8) xg_put64(data + p->off, val);
        else xg_put32(data + p->off, val);
        XG_ADD_RELOC(data_rva + p->off);
    }

    /* Entry stub. */
    {
        uint8_t *p = text + entry_off;
        uint32_t w = 0;
        if (dll && agg->ninits) {
            /* cmp dword ptr [esp+8], DLL_PROCESS_ATTACH; jne success */
            const uint8_t guard[] = {0x83, 0x7c, 0x24, 0x08, 0x01, 0x0f, 0x85};
            memcpy(p, guard, sizeof(guard));
            w += sizeof(guard);
            xg_put32(p + w, agg->ninits * 5u);
            w += 4;
        }
        for (uint32_t i = 0; i < agg->ninits; i++) {
            uint32_t target = (uint32_t)(text_va + agg->inits[i]);
            p[w++] = 0xE8;
            xg_put32(p + w, target - (uint32_t)(text_va + entry_off + w + 4u));
            w += 4;
        }
        if (dll) {
            p[w++] = 0xB8; xg_put32(p + w, 1); w += 4;
            p[w++] = 0xC2; p[w++] = 0x0C; p[w++] = 0x00; /* ret 12 */
        } else {
            p[w++] = 0x31; p[w++] = 0xC0; /* xor eax,eax */
            p[w++] = 0x50; p[w++] = 0x50; /* push argv; push argc */
            uint32_t main_va = (uint32_t)(text_va + agg->main_off);
            p[w++] = 0xE8;
            xg_put32(p + w, main_va - (uint32_t)(text_va + entry_off + w + 4u));
            w += 4;
            p[w++] = 0x83; p[w++] = 0xC4; p[w++] = 0x08; /* add esp,8 */
            p[w++] = 0x50; /* push eax */
            uint32_t exit_va = (uint32_t)(text_va + im.imports[exit_imp].thunk_off);
            p[w++] = 0xE8;
            xg_put32(p + w, exit_va - (uint32_t)(text_va + entry_off + w + 4u));
            w += 4;
            p[w++] = 0xCC;
        }
        while (w < entry_size) p[w++] = 0x90;
    }

    /* Import tables. */
    for (uint32_t d = 0; d < dll_count; d++) {
        memcpy(rdata + dll_name_off[d], dll_names[d], strlen(dll_names[d]) + 1);
        uint32_t first = UINT32_MAX, count = 0;
        for (uint32_t i = 0; i < im.count; i++) {
            if (strcmp(im.imports[i].dll, dll_names[d])) continue;
            if (first == UINT32_MAX) first = i;
            count++;
            uint8_t *h = rdata + im.imports[i].hint_off;
            h[0] = 0; h[1] = 0;
            memcpy(h + 2, im.imports[i].name, strlen(im.imports[i].name) + 1);
            uint32_t val = rdata_rva + im.imports[i].hint_off;
            xg_put32(rdata + im.imports[i].ilt_off, val);
            xg_put32(data + im.imports[i].iat_off, val);
        }
        xg_put32(rdata + im.imports[first].ilt_off + count * 4u, 0);
        xg_put32(data + im.imports[first].iat_off + count * 4u, 0);
        uint8_t *desc = rdata + desc_off + d * 20u;
        xg_put32(desc + 0, rdata_rva + im.imports[first].ilt_off);
        xg_put32(desc + 12, rdata_rva + dll_name_off[d]);
        xg_put32(desc + 16, data_rva + im.imports[first].iat_off);
    }

    /* Export directory. */
    if (dll && nexp) {
        memcpy(rdata + module_name_off, module_name, strlen(module_name) + 1);
        uint8_t *exp = rdata + exp_off;
        xg_put32(exp + 12, rdata_rva + module_name_off);
        xg_put32(exp + 16, 1);
        xg_put32(exp + 20, nexp);
        xg_put32(exp + 24, nexp);
        xg_put32(exp + 28, rdata_rva + eat_off);
        xg_put32(exp + 32, rdata_rva + enpt_off);
        xg_put32(exp + 36, rdata_rva + eot_off);
        for (uint32_t i = 0; i < nexp; i++) {
            uint32_t base = exports[i].is_code ? text_rva : data_rva;
            uint32_t rva = (uint32_t)(base + exports[i].offset);
            xg_put32(rdata + eat_off + i * 4u, rva);
            xg_put32(rdata + enpt_off + i * 4u, rdata_rva + ename_off[i]);
            xg_put16(rdata + eot_off + i * 2u, (uint16_t)i);
            memcpy(rdata + ename_off[i], exports[i].name, strlen(exports[i].name) + 1);
        }
    }

    /* Base reloc section. */
    uint32_t reloc_size = 0;
    uint8_t *reloc_buf = NULL;
    if (dll) reloc_buf = xg_base_relocs(rlocs, nrlocs, &reloc_size);
    uint32_t image_end = has_tls ? tls_rva + tls_size : data_rva + data_total;
    uint32_t image_size = reloc_size ? xg_align(reloc_rva + reloc_size, X86_PE_SECTION)
                                     : xg_align(image_end, X86_PE_SECTION);

    uint32_t text_raw = xg_align(text_size, X86_PE_FILE_ALIGN);
    uint32_t rdata_raw = xg_align(rdata_size, X86_PE_FILE_ALIGN);
    uint32_t data_raw = xg_align(data_total, X86_PE_FILE_ALIGN);
    uint32_t tls_raw = has_tls ? xg_align(tls_size, X86_PE_FILE_ALIGN) : 0u;
    uint32_t reloc_raw = reloc_size ? xg_align(reloc_size, X86_PE_FILE_ALIGN) : 0;
    uint32_t text_raw_off = X86_PE_HEADERS;
    uint32_t rdata_raw_off = text_raw_off + text_raw;
    uint32_t data_raw_off = rdata_raw_off + rdata_raw;
    uint32_t tls_raw_off = data_raw_off + data_raw;
    uint32_t reloc_raw_off = tls_raw_off + tls_raw;

    uint8_t header[X86_PE_HEADERS];
    memset(header, 0, sizeof(header));
    header[0] = 'M'; header[1] = 'Z';
    xg_put32(header + 0x3C, 0x40);
    memcpy(header + 0x40, "PE\0\0", 4);
    uint8_t *coff = header + 0x44;
    xg_put16(coff + 0, 0x014C); /* IMAGE_FILE_MACHINE_I386 */
    xg_put16(coff + 2, (uint16_t)(3 + (has_tls ? 1 : 0) + (reloc_size ? 1 : 0)));
    xg_put16(coff + 16, 224);
    xg_put16(coff + 18, dll ? 0x2102 : 0x0102);
    uint8_t *opt = coff + 20;
    xg_put16(opt + 0, 0x10B); /* PE32 */
    opt[2] = 1;
    xg_put32(opt + 4, text_raw);
    xg_put32(opt + 8, rdata_raw + data_raw + tls_raw + reloc_raw);
    xg_put32(opt + 16, text_rva + entry_off);
    xg_put32(opt + 20, text_rva);
    xg_put32(opt + 24, data_rva);
    xg_put32(opt + 28, X86_PE_BASE);
    xg_put32(opt + 32, X86_PE_SECTION);
    xg_put32(opt + 36, X86_PE_FILE_ALIGN);
    xg_put16(opt + 40, 6);
    xg_put16(opt + 48, 6);
    xg_put32(opt + 56, image_size);
    xg_put32(opt + 60, X86_PE_HEADERS);
    xg_put16(opt + 68, 3);
    xg_put16(opt + 70, 0);
    xg_put32(opt + 72, 0x100000);
    xg_put32(opt + 76, 0x1000);
    xg_put32(opt + 80, 0x100000);
    xg_put32(opt + 84, 0x1000);
    xg_put32(opt + 92, 16);
    uint8_t *dirs = opt + 96;
    if (dll && nexp) {
        xg_put32(dirs + 0, rdata_rva + exp_off);
        xg_put32(dirs + 4, exp_size);
    }
    if (dll_count) {
        xg_put32(dirs + 8, rdata_rva + desc_off);
        xg_put32(dirs + 12, (dll_count + 1u) * 20u);
        xg_put32(dirs + 12 * 8, data_rva);
        xg_put32(dirs + 12 * 8 + 4, data_total);
    }
    if (has_tls) {
        xg_put32(dirs + 9 * 8 + 0, tls_rva + tls_dir_off);
        xg_put32(dirs + 9 * 8 + 4, 24);
    }
    if (reloc_size) {
        xg_put32(dirs + 5 * 8, reloc_rva);
        xg_put32(dirs + 5 * 8 + 4, reloc_size);
    }
    uint8_t *sec = opt + 224;
    unsigned secidx = 0;
    xg_section_hdr(sec + 40u * secidx++, ".text", text_size, text_rva, text_raw, text_raw_off, 0x60500020);
    xg_section_hdr(sec + 40u * secidx++, ".rdata", rdata_size, rdata_rva, rdata_raw, rdata_raw_off, 0x40400040);
    xg_section_hdr(sec + 40u * secidx++, ".data", data_total, data_rva, data_raw, data_raw_off, 0xC0400040);
    if (has_tls)
        xg_section_hdr(sec + 40u * secidx++, ".tls", tls_size, tls_rva, tls_raw, tls_raw_off, 0xC0400040);
    if (reloc_size)
        xg_section_hdr(sec + 40u * secidx++, ".reloc", reloc_size, reloc_rva, reloc_raw,
                       reloc_raw_off, 0x42400040);

    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "cfabric: cannot create '%s'\n", path);
        return 1;
    }
    if (fwrite(header, 1, sizeof(header), f) != sizeof(header)) cf_die(0, "short write");
    xg_pad_write(f, text, text_size, text_raw);
    xg_pad_write(f, rdata, rdata_size, rdata_raw);
    xg_pad_write(f, data, data_total, data_raw);
    if (has_tls) xg_pad_write(f, tls, tls_size, tls_raw);
    if (reloc_size) xg_pad_write(f, reloc_buf, reloc_size, reloc_raw);
    if (fclose(f) != 0) cf_die(0, "cannot finish '%s'", path);

    #undef XG_ADD_RELOC
    free(rlocs); free(reloc_buf); free(text); free(rdata); free(data); free(tls);
    free(exports); free(ename_off);
    return 0;
}

static int xg_single_agg(X86Agg *agg) {
    memset(agg, 0, sizeof(*agg));
    return xg_snapshot_unit(agg);
}

static void xg_free(X86Agg *agg) {
    free(agg->code); free(agg->data); free(agg->tls); free(agg->str);
    for (uint32_t i = 0; i < agg->nfix; i++) free(agg->fix[i].name);
    for (uint32_t i = 0; i < agg->nptr; i++) free(agg->ptr[i].name);
    for (uint32_t i = 0; i < agg->nsym; i++) free(agg->sym[i].name);
    free(agg->fix); free(agg->ptr); free(agg->sym); free(agg->inits);
    memset(agg, 0, sizeof(*agg));
}

int cf_pe_x86_write(const char *path, bool linked) {
    (void)linked;
    X86Agg agg;
    if (xg_single_agg(&agg)) { xg_free(&agg); return 1; }
    int rc = xg_write_pe(&agg, path, false);
    xg_free(&agg);
    return rc;
}

int cf_pe_x86_write_dll(const char *path, bool linked) {
    (void)linked;
    X86Agg agg;
    if (xg_single_agg(&agg)) { xg_free(&agg); return 1; }
    int rc = xg_write_pe(&agg, path, true);
    xg_free(&agg);
    return rc;
}

int cf_x86_link_pe_files(const char *const *paths, int count, const char *out_path, bool shared) {
    if (count <= 0) cf_die(0, "--link requires at least one input file");
    X86Agg agg;
    memset(&agg, 0, sizeof(agg));
    uint32_t saved_flags = g_cf.cli_flags;
    g_cf.cli_flags &= ~CLI_HOSTED_EXE;
    g_cf.cli_flags |= CLI_HOSTED_OBJ;
    for (int i = 0; i < count; i++) {
        size_t n = strlen(paths[i]);
        if (!((n >= 2 && !strcmp(paths[i] + n - 2, ".c")) ||
              (n >= 2 && !strcmp(paths[i] + n - 2, ".i"))))
            cf_die(0, "self-contained linking supports C sources only ('%s')", paths[i]);
        const char *src = cf_load_source(paths[i]);
        if (!src) {
            fprintf(stderr, "%s\n", g_cf.last_err);
            xg_free(&agg); g_cf.cli_flags = saved_flags;
            return 1;
        }
        cf_frontend_compile(CF_LANG_C, src, paths[i]);
        if (xg_snapshot_unit(&agg)) {
            xg_free(&agg); g_cf.cli_flags = saved_flags;
            return 1;
        }
    }
    g_cf.cli_flags = saved_flags;
    int rc = xg_select_definitions(&agg) || xg_write_pe(&agg, out_path, shared);
    xg_free(&agg);
    return rc;
}

/* --- COFF i386 relocatable object --------------------------------------- */
typedef struct { char *name; uint32_t value, section; uint16_t type; uint8_t storage; uint8_t aux; } X86CoffSym;

static const char *xg_coff_name(const char *name, char *buf, size_t cap) {
    if (!strncmp(name, "cf.", 3) || !strncmp(name, ".L", 2) || name[0] == '_') {
        snprintf(buf, cap, "%s", name);
    } else {
        snprintf(buf, cap, "_%s", name);
    }
    return buf;
}

static uint32_t xg_coff_undef(X86CoffSym *syms, uint32_t first, uint32_t *count,
                              const char *name, bool weak, bool literal) {
    char buf[CF_IDENT_SIZE + 8];
    if (!literal) name = xg_coff_name(name, buf, sizeof(buf));
    for (uint32_t i = first; i < *count; i++)
        if (syms[i].name && !syms[i].section && !strcmp(syms[i].name, name)) return i;
    if (weak) {
        /* Use an absolute zero fallback for an unresolved weak external. */
        char alternate[48];
        snprintf(alternate, sizeof(alternate), ".weak.%u", *count);
        syms[(*count)++] = (X86CoffSym){xg_strdup(alternate), 0, UINT16_MAX, 0, 3, 0};
    }
    uint32_t id = *count;
    syms[id] = (X86CoffSym){xg_strdup(name), 0, 0, 0, weak ? 105 : 2, weak};
    *count += weak ? 2 : 1;
    return id;
}

int cf_coff_x86_write(const char *path) {
    X86Agg agg;
    if (xg_single_agg(&agg)) { xg_free(&agg); return 1; }
    uint32_t secs = 4;
    uint32_t sec_size[4] = {agg.code_len, agg.str_len, agg.data_len, 0};
    const char *sec_name[4] = {".text", ".rdata", ".data", ".bss"};
    const uint8_t *sec_data[4] = {agg.code, agg.str, agg.data, NULL};
    uint32_t chars[4] = {0x60500020, 0x40300040, 0xC0300040, 0xC0300080};

    /* Symbol table: section symbols + one per snapshot symbol + undefined
     * extern names. */
    uint32_t maxsyms = secs * 2 + agg.nsym + 3 * (agg.nfix + agg.nptr) + 8;
    X86CoffSym *syms = calloc(maxsyms, sizeof(*syms));
    if (!syms) cf_die(0, "out of memory");
    uint32_t nsyms = 0;
    uint32_t sec_sym[4];
    for (uint32_t i = 0; i < secs; i++) {
        sec_sym[i] = nsyms;
        syms[nsyms] = (X86CoffSym){xg_strdup(sec_name[i]), 0, i + 1, 0, 3, 1};
        nsyms += 2;
    }
    /* Map snapshot symbols to COFF indices. */
    uint32_t *agg_sym_idx = calloc(agg.nsym ? agg.nsym : 1, sizeof(*agg_sym_idx));
    if (!agg_sym_idx) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < agg.nsym; i++) {
        char buf[CF_IDENT_SIZE + 8];
        const char *nm = agg.sym[i].is_static || !strncmp(agg.sym[i].name, "cf.", 3)
                         ? agg.sym[i].name : xg_coff_name(agg.sym[i].name, buf, sizeof(buf));
        uint32_t sec = agg.sym[i].is_code ? 1 : 3;
        agg_sym_idx[i] = nsyms;
        syms[nsyms].name = xg_strdup(nm);
        syms[nsyms].value = agg.sym[i].offset;
        syms[nsyms].section = sec;
        syms[nsyms].type = agg.sym[i].is_code ? 0x20 : 0;
        syms[nsyms].storage = agg.sym[i].is_static ? 3 : 2;
        nsyms++;
    }
    uint32_t first_undef = nsyms;

    /* Helper: find a defined symbol covering offset in a space (0 code,1 data,2 string). */
    #define XG_SYM_FOR(dst_, space_, off_, addend_) do { \
        uint32_t _sym = UINT32_MAX; uint32_t _bo = 0; (void)_bo; \
        if ((space_) == 2) { _sym = sec_sym[1]; } \
        else { \
            bool _best = false; \
            for (uint32_t _i = 0; _i < agg.nsym; _i++) { \
                if ((agg.sym[_i].is_code ? 0u : 1u) != (uint32_t)(space_)) continue; \
                if (agg.sym[_i].offset <= (off_) && (!_best || agg.sym[_i].offset > _bo)) { \
                    _best = true; _bo = agg.sym[_i].offset; _sym = agg_sym_idx[_i]; \
                } \
            } \
            if (_sym == UINT32_MAX) _sym = sec_sym[(space_) == 0 ? 0 : 2]; \
        } \
        (void)(addend_); (dst_) = _sym; \
    } while (0)

    /* Build COFF sections relocs. */
    typedef struct { uint32_t off, sym; uint16_t type; } X86CoffRel;
    X86CoffRel *rels[4] = {0};
    uint32_t nrel[4] = {0}, relcap[4] = {0};
    #define XG_REL_ADD(sec_, off_, sym_, type_) do { \
        uint32_t _s = (sec_); \
        if (nrel[_s] == relcap[_s]) { \
            relcap[_s] = relcap[_s] ? relcap[_s] * 2u : 16u; \
            rels[_s] = realloc(rels[_s], relcap[_s] * sizeof(*rels[_s])); \
            if (!rels[_s]) cf_die(0, "out of memory"); \
        } \
        rels[_s][nrel[_s]++] = (X86CoffRel){(off_), (sym_), (type_)}; \
    } while (0)

    for (uint32_t i = 0; i < agg.nfix; i++) {
        X86FixRec *f = &agg.fix[i];
        if (f->off + 4 > agg.code_len) continue;
        uint32_t addend = 0, symidx;
        if (f->kind == XF_IMG_REL_CODE) {
            XG_SYM_FOR(symidx, 0, f->target, 0);
            uint32_t best = 0; bool have = false;
            for (uint32_t k = 0; k < agg.nsym; k++)
                if (agg.sym[k].is_code && agg.sym[k].offset <= f->target &&
                    (!have || agg.sym[k].offset > best)) { best = agg.sym[k].offset; have = true; }
            addend = have ? f->target - best : 0;
            xg_put32(agg.code + f->off, (uint32_t)((int32_t)addend - 4 + (int32_t)f->addend));
            XG_REL_ADD(0, f->off, symidx, 0x0014);
        } else if (f->kind == XF_IMG_ABS_CODE || f->kind == XF_IMG_ABS_DATA ||
                   f->kind == XF_IMG_ABS_STRING) {
            uint32_t space = f->kind == XF_IMG_ABS_CODE ? 0 :
                             f->kind == XF_IMG_ABS_DATA ? 1 : 2;
            uint32_t best = 0; bool have = false;
            if (space != 2)
                for (uint32_t k = 0; k < agg.nsym; k++)
                    if ((agg.sym[k].is_code ? 0u : 1u) == space && agg.sym[k].offset <= f->target &&
                        (!have || agg.sym[k].offset > best)) { best = agg.sym[k].offset; have = true; }
            addend = (have ? f->target - best : f->target) + (uint32_t)f->addend;
            if (space == 2) symidx = sec_sym[1];
            else XG_SYM_FOR(symidx, space, f->target, 0);
            xg_put32(agg.code + f->off, addend);
            XG_REL_ADD(0, f->off, symidx, 0x0006);
        } else if (f->kind == XF_IMG_REL_EXT) {
            int sid = xg_lookup(&agg, f->name);
            symidx = sid >= 0 ? agg_sym_idx[sid] : xg_coff_undef(syms, first_undef, &nsyms, f->name, f->weak, f->literal);
            xg_put32(agg.code + f->off, (uint32_t)(-4 + f->addend));
            XG_REL_ADD(0, f->off, symidx, 0x0014);
        } else if (f->kind == XF_IMG_ABS_EXT) {
            int sid = xg_lookup(&agg, f->name);
            symidx = sid >= 0 ? agg_sym_idx[sid] : xg_coff_undef(syms, first_undef, &nsyms, f->name, f->weak, f->literal);
            xg_put32(agg.code + f->off, (uint32_t)f->addend);
            XG_REL_ADD(0, f->off, symidx, 0x0006);
        }
    }
    for (uint32_t i = 0; i < agg.nptr; i++) {
        X86PtrRec *p = &agg.ptr[i];
        if (p->off + 4 > agg.data_len) continue;
        uint32_t symidx, addend = 0;
        if (p->space == 3) {
            int sid = xg_lookup(&agg, p->name);
            symidx = sid >= 0 ? agg_sym_idx[sid] : xg_coff_undef(syms, first_undef, &nsyms, p->name, p->weak, p->literal);
        } else {
            uint32_t best = 0; bool have = false;
            if (p->space != 2)
                for (uint32_t k = 0; k < agg.nsym; k++)
                    if ((agg.sym[k].is_code ? 0u : 1u) == p->space && agg.sym[k].offset <= p->target &&
                        (!have || agg.sym[k].offset > best)) { best = agg.sym[k].offset; have = true; }
            addend = (uint32_t)((have ? p->target - best : p->target) + p->addend);
            if (p->space == 2) symidx = sec_sym[1];
        else XG_SYM_FOR(symidx, p->space, p->target, 0);
        }
        xg_put32(agg.data + p->off, addend);
        XG_REL_ADD(2, p->off, symidx, 0x0006);
    }
    #undef XG_SYM_FOR
    #undef XG_REL_ADD

    /* String table. */
    uint32_t strtab_size = 4, strtab_cap = 256;
    uint8_t *strtab = calloc(1, strtab_cap);
    if (!strtab) cf_die(0, "out of memory");
    uint32_t *name_off = calloc(nsyms ? nsyms : 1, sizeof(*name_off));
    if (!name_off) cf_die(0, "out of memory");
    for (uint32_t i = 0; i < nsyms; i++) {
        if (!syms[i].name) continue;
        const char *nm = syms[i].name;
        size_t n = strlen(nm);
        if (n <= 8) continue;
        if (strtab_size + n + 1 > strtab_cap) {
            while (strtab_size + n + 1 > strtab_cap) strtab_cap *= 2;
            strtab = realloc(strtab, strtab_cap);
            if (!strtab) cf_die(0, "out of memory");
            memset(strtab + strtab_size, 0, strtab_cap - strtab_size);
        }
        name_off[i] = strtab_size;
        memcpy(strtab + strtab_size, nm, n + 1);
        strtab_size += (uint32_t)n + 1;
    }
    xg_put32(strtab, strtab_size);

    /* Layout. */
    uint32_t off = 20u + secs * 40u;
    uint32_t raw_off[4] = {0}, rel_off[4] = {0};
    for (uint32_t i = 0; i < secs; i++) {
        if (!sec_size[i]) continue;
        raw_off[i] = off;
        off = xg_align(off + sec_size[i], 4u);
    }
    for (uint32_t i = 0; i < secs; i++) {
        if (!nrel[i]) continue;
        rel_off[i] = off;
        off += nrel[i] * 10u;
    }
    uint32_t symoff = xg_align(off, 4u);
    uint32_t total = symoff + nsyms * 18u + strtab_size;
    uint8_t *file = calloc(1, total);
    if (!file) cf_die(0, "out of memory");
    xg_put16(file, 0x014C);
    xg_put16(file + 2, (uint16_t)secs);
    xg_put32(file + 8, symoff);
    xg_put32(file + 12, nsyms);
    for (uint32_t i = 0; i < secs; i++) {
        uint8_t *p = file + 20u + i * 40u;
        memcpy(p, sec_name[i], strlen(sec_name[i]));
        xg_put32(p + 16, sec_size[i]);
        xg_put32(p + 20, raw_off[i]);
        xg_put32(p + 24, rel_off[i]);
        xg_put16(p + 32, nrel[i] > UINT16_MAX ? UINT16_MAX : (uint16_t)nrel[i]);
        xg_put32(p + 36, chars[i]);
    }
    for (uint32_t i = 0; i < secs; i++)
        if (sec_size[i] && sec_data[i]) memcpy(file + raw_off[i], sec_data[i], sec_size[i]);
    for (uint32_t i = 0; i < secs; i++) {
        uint8_t *p = file + rel_off[i];
        for (uint32_t j = 0; j < nrel[i]; j++, p += 10) {
            xg_put32(p, rels[i][j].off);
            xg_put32(p + 4, rels[i][j].sym);
            xg_put16(p + 8, rels[i][j].type);
        }
    }
    uint8_t *symtab = file + symoff;
    for (uint32_t i = 0; i < nsyms; i++) {
        X86CoffSym *s = &syms[i];
        uint8_t *p = symtab + i * 18u;
        if (!s->name) {
            if (i && syms[i - 1].storage == 105) {
                xg_put32(p, i - 2); /* fallback precedes the weak symbol */
                xg_put32(p + 4, 3); /* IMAGE_WEAK_EXTERN_SEARCH_ALIAS */
            }
            continue;
        }
        const char *nm = s->name;
        size_t n = strlen(nm);
        if (n <= 8) memcpy(p, nm, n);
        else { xg_put32(p, 0); xg_put32(p + 4, name_off[i]); }
        xg_put32(p + 8, s->value);
        xg_put16(p + 12, (uint16_t)s->section);
        xg_put16(p + 14, s->type);
        p[16] = s->storage;
        p[17] = s->aux;
    }
    /* Section aux entries. */
    for (uint32_t i = 0; i < secs; i++) {
        uint32_t idx = sec_sym[i] + 1;
        uint8_t *p = symtab + idx * 18u;
        xg_put32(p, sec_size[i]);
        xg_put16(p + 4, nrel[i] > UINT16_MAX ? UINT16_MAX : (uint16_t)nrel[i]);
        xg_put16(p + 12, (uint16_t)(i + 1));
    }
    memcpy(file + symoff + nsyms * 18u, strtab, strtab_size);

    FILE *out = fopen(path, "wb");
    if (!out) {
        fprintf(stderr, "cfabric: cannot create '%s'\n", path);
        return 1;
    }
    bool ok = fwrite(file, 1, total, out) == total && fclose(out) == 0;
    if (!ok) fprintf(stderr, "cfabric: short write to '%s'\n", path);
    free(file); free(strtab); free(name_off);
    for (uint32_t i = 0; i < nsyms; i++) free(syms[i].name);
    free(syms); free(agg_sym_idx);
    for (int i = 0; i < 4; i++) free(rels[i]);
    xg_free(&agg);
    return ok ? 0 : 1;
}

/* --- IA-32 Linux/BSD ELF32 hosted executable ---------------------------- */
typedef struct { char name[CF_IDENT_SIZE]; uint32_t got_off, thunk_off; } X86E32Import;

static int xg_e32_imp(X86E32Import *im, uint32_t *n, const char *name) {
    for (uint32_t i = 0; i < *n; i++) if (!strcmp(im[i].name, name)) return (int)i;
    if (*n >= 512) cf_die(0, "too many IA-32 ELF imports");
    snprintf(im[*n].name, sizeof(im[*n].name), "%s", name);
    return (int)(*n)++;
}

static int xg_elf32_write(X86Agg *agg, const char *path, bool shared, const char *soname) {
    if (!shared && !agg->has_main) { fprintf(stderr, "cfabric: --exe requires main()\n"); return 1; }
    uint32_t tls_words = 0, ntls_syms = 0;
    for (uint32_t i = 0; i < agg->nsym; i++) {
        agg->sym[i].tls_slot = UINT32_MAX;
        if (agg->sym[i].is_tls) ntls_syms++;
    }
    /* Each referenced symbol gets one TP offset in executables or a
     * {module, offset} tls_index in shared libraries. */
    for (uint32_t i = 0; i < agg->nfix; i++) {
        X86FixRec *f = &agg->fix[i];
        if (f->kind != XF_IMG_ABS_TLS) continue;
        X86Sym *s = &agg->sym[f->target];
        if (s->tls_slot != UINT32_MAX) continue;
        s->tls_slot = tls_words;
        tls_words += shared ? 2u : 1u;
    }
    bool has_tls = agg->tls_size != 0 || ntls_syms != 0;
    X86E32Import *im = calloc(512, sizeof(*im));
    uint32_t nimp = 0;
    if (!im) cf_die(0, "out of memory");
    bool direct = !shared && cf_elf_direct_entry();
    int start_idx = -1;
    if (!shared) {
        const char *entry_name = direct ? "exit" : "__libc_start_main";
        start_idx = xg_e32_imp(im, &nimp, entry_name);
    }
    for (uint32_t i = 0; i < agg->nfix; i++) {
        X86FixRec *f = &agg->fix[i];
        if (f->kind != XF_IMG_REL_EXT && f->kind != XF_IMG_ABS_EXT) continue;
        int sid = xg_lookup(agg, f->name);
        if (sid >= 0) {
            f->target = agg->sym[sid].offset;
            f->is_var = (uint8_t)!agg->sym[sid].is_code;
            if (f->kind == XF_IMG_ABS_EXT)
                f->kind = agg->sym[sid].is_code ? XF_IMG_ABS_CODE : XF_IMG_ABS_DATA;
            else f->kind = XF_IMG_REL_CODE;
        } else {
            if (f->is_var) {
                fprintf(stderr, "cfabric: imported data symbol '%s' is not supported in IA-32 ELF\n",
                        f->name);
                free(im); return 1;
            }
            f->target = (uint32_t)xg_e32_imp(im, &nimp, f->name);
        }
    }
    for (uint32_t i = 0; i < agg->nptr; i++) {
        X86PtrRec *p = &agg->ptr[i];
        if (p->space != 3) continue;
        int sid = xg_lookup(agg, p->name);
        if (sid >= 0) {
            p->space = agg->sym[sid].is_code ? 0 : 1;
            p->target = agg->sym[sid].offset;
        } else if (!p->is_var) {
            p->space = 3;
            p->target = (uint32_t)xg_e32_imp(im, &nimp, p->name);
        } else {
            fprintf(stderr, "cfabric: imported data pointer '%s' is not supported in IA-32 ELF\n",
                    p->name);
            free(im); return 1;
        }
    }
    X86Export *exports = NULL;
    uint32_t nexports = 0;
    {
        exports = calloc((agg->nsym ? agg->nsym : 1) + 1, sizeof(*exports));
        if (!exports) cf_die(0, "out of memory");
        for (uint32_t i = 0; i < agg->nsym; i++) {
            if (!agg->sym[i].is_export || agg->sym[i].is_static) continue;
            if (!shared && agg->sym[i].is_tls) continue; /* keep TLS STT_TLS local for IE */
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
        qsort(exports, nexports, sizeof(*exports), xg_export_cmp);
    }

    const char *interp = cf_elf_interp_path();
    const char *libc = cf_elf_libc_soname();
    const char *soname_s = soname && *soname ? soname : "libcfabric.so";
    uint32_t interp_size = shared ? 0 : (uint32_t)strlen(interp) + 1;
    uint32_t phnum = (shared ? 4u : 5u) + (has_tls ? 1u : 0u);
    uint32_t hdr_size = 52u + phnum * 32u;
    uint32_t interp_off = hdr_size;
    uint32_t text_off = shared ? xg_align(hdr_size, 16)
                               : xg_align(interp_off + interp_size, 16);
    uint64_t base = shared ? 0 : 0x08048000ULL;
    uint64_t text_va = base + text_off;
    uint32_t code_size = xg_align(agg->code_len, 16);
    uint32_t thunk_off = code_size;
    uint32_t thunk_size = nimp * 6u;
    uint32_t entry_off = xg_align(thunk_off + thunk_size, 16);
    uint32_t entry_size = shared ? 0 : 80u;
    uint32_t text_size = xg_align(entry_off + entry_size, 16);
    uint64_t entry_va = text_va + entry_off;
    uint32_t const_off = xg_align(text_off + text_size, 16);
    uint64_t const_va = base + const_off;
    uint32_t const_size = agg->str_len;

    /* Count text-relative relocations needed by a shared object. */
    uint32_t ntextrel = 0;
    if (shared) {
        for (uint32_t i = 0; i < agg->nfix; i++) {
            uint8_t k = agg->fix[i].kind;
            if (k == XF_IMG_ABS_CODE || k == XF_IMG_ABS_DATA ||
                k == XF_IMG_ABS_STRING || k == XF_IMG_ABS_EXT ||
                k == XF_IMG_ABS_TLS) ntextrel++;
        }
        ntextrel += nimp; /* absolute address in each import thunk */
    }
    uint32_t nrel = (shared ? (nimp + ntextrel + agg->nptr) : nimp) + tls_words;
    uint32_t rel_entsize = shared ? 8u : 12u;

    size_t dcap = 64 + (size_t)(nimp + nexports + 1) * (CF_IDENT_SIZE + 8);
    uint8_t *dynstr = calloc(1, dcap);
    uint32_t *name_off = calloc(nimp ? nimp : 1, sizeof(*name_off));
    uint32_t *exp_name_off = calloc(nexports ? nexports : 1, sizeof(*exp_name_off));
    if (!dynstr || !name_off || !exp_name_off) cf_die(0, "out of memory");
    uint32_t dlen = 1, needed_off = 1;
    size_t ln = strlen(libc) + 1;
    memcpy(dynstr + dlen, libc, ln); dlen += (uint32_t)ln;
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
    uint32_t dynstr_off = xg_align(const_off + const_size, 4);
    uint32_t dynsym_off = xg_align(dynstr_off + dlen, 4);
    uint32_t nsyms = 1 + nimp + nexports + ntls_syms;
    uint32_t dynsym_size = nsyms * 16u;
    uint32_t nbucket = (nimp + nexports) ? nimp + nexports : 1;
    uint32_t hash_off = xg_align(dynsym_off + dynsym_size, 4);
    uint32_t hash_size = 8u + nbucket * 4u + nsyms * 4u;
    uint32_t rela_off = xg_align(hash_off + hash_size, 4);
    uint32_t rela_size = nrel * rel_entsize;
    uint32_t rx_end = xg_align(rela_off + rela_size, 16);
    uint32_t data_off = xg_align(rx_end, X86_PE_SECTION);
    uint32_t got_off = xg_align(agg->data_len, 4);
    uint32_t got_size = nimp * 4u;
    uint32_t tls_got_off = xg_align(got_off + got_size, 4);
    uint32_t tls_got_size = tls_words * 4u;
    uint32_t dynamic_rel = xg_align(tls_got_off + tls_got_size, 4);
    uint32_t ndyn = shared ? 12u : 10u;
    uint32_t dynamic_size = ndyn * 8u;
    uint32_t tls_file_rel = xg_align(dynamic_rel + dynamic_size, has_tls ? 16u : 4u);
    uint32_t tls_file_off = data_off + tls_file_rel;
    uint32_t rw_file_size = tls_file_rel + agg->tls_size;
    uint32_t rw_memsz = xg_align(rw_file_size, X86_PE_SECTION);
    uint64_t rw_va = base + data_off;
    uint64_t got_va = rw_va + got_off;
    uint64_t tls_got_va = rw_va + tls_got_off;
    uint64_t tls_va = rw_va + tls_file_rel;
    uint64_t dynamic_va = rw_va + dynamic_rel;
    uint64_t dynstr_va = base + dynstr_off;
    uint64_t dynsym_va = base + dynsym_off;
    uint64_t hash_va = base + hash_off;
    uint64_t rela_va = base + rela_off;
    uint64_t file_size = (uint64_t)data_off + rw_file_size;

    uint32_t *tls_dynidx = calloc(agg->nsym ? agg->nsym : 1, sizeof(*tls_dynidx));
    if (!tls_dynidx) cf_die(0, "out of memory");
    uint32_t tls_dyn_base = 1 + nimp + nexports;
    for (uint32_t i = 0; i < nexports; i++)
        if (agg->sym[exports[i].sym].is_tls)
            tls_dynidx[exports[i].sym] = 1u + nimp + i;
    uint32_t tls_pos = 0;
    for (uint32_t i = 0; i < agg->nsym; i++)
        if (agg->sym[i].is_tls && !tls_dynidx[i]) tls_dynidx[i] = tls_dyn_base + tls_pos++;
    uint8_t *file = calloc((size_t)file_size, 1);
    if (!file) cf_die(0, "out of memory");
    if (interp_size) memcpy(file + interp_off, interp, interp_size);
    if (agg->code_len) memcpy(file + text_off, agg->code, agg->code_len);
    if (const_size) memcpy(file + const_off, agg->str, const_size);
    if (agg->data_len) memcpy(file + data_off, agg->data, agg->data_len);
    if (agg->tls_size) memcpy(file + tls_file_off, agg->tls, agg->tls_size);
    memcpy(file + dynstr_off, dynstr, dlen);

    for (uint32_t i = 0; i < nimp; i++) {
        im[i].thunk_off = thunk_off + i * 6u;
        im[i].got_off = i * 4u;
        uint8_t *t = file + text_off + im[i].thunk_off;
        t[0] = 0xFF; t[1] = 0x25;
        xg_put32(t + 2, (uint32_t)(got_va + im[i].got_off));
    }
    for (uint32_t i = 0; i < agg->nfix; i++) {
        X86FixRec *f = &agg->fix[i];
        uint32_t target;
        switch (f->kind) {
        case XF_IMG_REL_CODE:
            target = (uint32_t)(text_va + f->target);
            xg_put32(file + text_off + f->off,
                     (uint32_t)(target - (uint32_t)(text_va + f->off + 4u)));
            break;
        case XF_IMG_REL_EXT:
            target = (uint32_t)(text_va + im[f->target].thunk_off);
            xg_put32(file + text_off + f->off,
                     (uint32_t)(target - (uint32_t)(text_va + f->off + 4u)));
            break;
        case XF_IMG_ABS_CODE:
            xg_put32(file + text_off + f->off, (uint32_t)(text_va + f->target));
            break;
        case XF_IMG_ABS_DATA:
            xg_put32(file + text_off + f->off, (uint32_t)(rw_va + f->target));
            break;
        case XF_IMG_ABS_STRING:
            xg_put32(file + text_off + f->off, (uint32_t)(const_va + f->target));
            break;
        case XF_IMG_ABS_EXT:
            xg_put32(file + text_off + f->off, (uint32_t)(text_va + im[f->target].thunk_off));
            break;
        case XF_IMG_ABS_TLS: {
            uint32_t slot_va = (uint32_t)(tls_got_va + agg->sym[f->target].tls_slot * 4u);
            xg_put32(file + text_off + f->off, slot_va);
            break;
        }
        default: break;
        }
    }
    for (uint32_t i = 0; i < agg->nptr; i++) {
        X86PtrRec *p = &agg->ptr[i];
        if (p->off + 4 > agg->data_len) continue;
        uint32_t val;
        if (p->space == 0) val = (uint32_t)(text_va + p->target);
        else if (p->space == 1) val = (uint32_t)(rw_va + p->target);
        else if (p->space == 2) val = (uint32_t)(const_va + p->target);
        else val = (uint32_t)(text_va + im[p->target].thunk_off);
        val += (uint32_t)p->addend;
        xg_put32(file + data_off + p->off, val);
    }
    if (!shared) {
        uint8_t *e = file + text_off + entry_off;
        uint32_t w = 0;
        for (uint32_t i = 0; i < agg->ninits; i++) {
            e[w++] = 0xE8;
            xg_put32(e + w, (uint32_t)(text_va + agg->inits[i] - (entry_va + w + 4u)));
            w += 4;
        }
        uint32_t main_va = (uint32_t)(text_va + agg->main_off);
        uint32_t call_va = (uint32_t)(text_va + im[start_idx].thunk_off);
        if (direct) {
            e[w++] = 0x8B; e[w++] = 0x34; e[w++] = 0x24;
            e[w++] = 0x8D; e[w++] = 0x7C; e[w++] = 0x24; e[w++] = 0x04;
            e[w++] = 0x8D; e[w++] = 0x54; e[w++] = 0xB7; e[w++] = 0x04;
            e[w++] = 0x52; e[w++] = 0x57; e[w++] = 0x56;
            e[w++] = 0xE8; xg_put32(e + w, main_va - (entry_va + w + 4u)); w += 4;
            e[w++] = 0x83; e[w++] = 0xC4; e[w++] = 0x0C;
            e[w++] = 0x50;
            e[w++] = 0xE8; xg_put32(e + w, call_va - (entry_va + w + 4u)); w += 4;
            e[w++] = 0xCC;
        } else {
            e[w++] = 0x8B; e[w++] = 0x34; e[w++] = 0x24;
            e[w++] = 0x8D; e[w++] = 0x7C; e[w++] = 0x24; e[w++] = 0x04;
            e[w++] = 0x89; e[w++] = 0xE0;
            e[w++] = 0x31; e[w++] = 0xC9;
            e[w++] = 0x50; e[w++] = 0x51; e[w++] = 0x51; e[w++] = 0x51;
            e[w++] = 0x57; e[w++] = 0x56;
            e[w++] = 0x68; xg_put32(e + w, main_va); w += 4;
            e[w++] = 0xE8; xg_put32(e + w, call_va - (entry_va + w + 4u)); w += 4;
            e[w++] = 0xCC;
        }
        while (w < entry_size) e[w++] = 0x90;
    }
    for (uint32_t i = 0; i < nimp; i++) {
        uint8_t *s = file + dynsym_off + (i + 1u) * 16u;
        xg_put32(s, name_off[i]);
        s[12] = 0x10;
    }
    for (uint32_t i = 0; i < nexports; i++) {
        uint8_t *s = file + dynsym_off + (1u + nimp + i) * 16u;
        xg_put32(s, exp_name_off[i]);
        bool tls = agg->sym[exports[i].sym].is_tls;
        s[12] = (uint8_t)(0x10 | (tls ? 6 : exports[i].is_code ? 2 : 1));
        if (agg->sym[exports[i].sym].tls_protected) s[13] = 3; /* STV_PROTECTED */
        xg_put16(s + 14, 1);
        uint32_t val = exports[i].offset;
        if (!tls) val += (uint32_t)(exports[i].is_code ? text_va : rw_va);
        xg_put32(s + 4, val);
    }
    for (uint32_t i = 0; i < agg->nsym; i++) {
        if (tls_dynidx[i] < tls_dyn_base) continue;
        uint8_t *s = file + dynsym_off + tls_dynidx[i] * 16u;
        xg_put32(s, 0);
        xg_put32(s + 4, agg->sym[i].offset);
        xg_put32(s + 8, 0);
        s[12] = 0x06; /* STB_LOCAL, STT_TLS */
        s[13] = 0;
        xg_put16(s + 14, 1);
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
    xg_put32(file + hash_off, nbucket);
    xg_put32(file + hash_off + 4, nsyms);
    for (uint32_t i = 0; i < nbucket; i++) xg_put32(file + hash_off + 8 + i * 4, buckets[i]);
    for (uint32_t i = 0; i < nsyms; i++)
        xg_put32(file + hash_off + 8 + nbucket * 4 + i * 4, chains[i]);
    free(buckets); free(chains);
    uint32_t ri = 0;
    for (uint32_t i = 0; i < nimp; i++, ri++) {
        if (shared) {
            uint8_t *r = file + rela_off + ri * 8u;
            xg_put32(r, (uint32_t)(got_va + im[i].got_off));
            xg_put32(r + 4, ((i + 1u) << 8) | 6u);
        } else {
            uint8_t *r = file + rela_off + ri * 12u;
            xg_put32(r, (uint32_t)(got_va + im[i].got_off));
            xg_put32(r + 4, ((i + 1u) << 8) | 6u);
            xg_put32(r + 8, 0);
        }
    }
    for (uint32_t i = 0; i < agg->nsym; i++) {
        uint32_t slot = agg->sym[i].tls_slot;
        if (slot == UINT32_MAX) continue;
        uint32_t addr = (uint32_t)(tls_got_va + slot * 4u);
        uint32_t sym = tls_dynidx[i] << 8;
        if (shared) {
            uint8_t *r = file + rela_off + ri * 8u;
            xg_put32(r, addr);
            xg_put32(r + 4, sym | 35u); /* R_386_TLS_DTPMOD32 */
            xg_put32(r + 8, addr + 4u);
            xg_put32(r + 12, sym | 36u); /* R_386_TLS_DTPOFF32 */
            ri += 2;
        } else {
            uint8_t *r = file + rela_off + ri * 12u;
            xg_put32(r, addr);
            xg_put32(r + 4, sym | 14u); /* R_386_TLS_TPOFF */
            xg_put32(r + 8, 0);
            ri++;
        }
    }
    if (shared) {
        for (uint32_t i = 0; i < nimp; i++, ri++) {
            uint8_t *r = file + rela_off + ri * 8u;
            xg_put32(r, (uint32_t)(text_va + im[i].thunk_off + 2u));
            xg_put32(r + 4, 8u); /* R_386_RELATIVE */
        }
        for (uint32_t i = 0; i < agg->nfix; i++, ri++) {
            X86FixRec *f = &agg->fix[i];
            uint8_t k = f->kind;
            if (!(k == XF_IMG_ABS_CODE || k == XF_IMG_ABS_DATA ||
                  k == XF_IMG_ABS_STRING || k == XF_IMG_ABS_EXT ||
                  k == XF_IMG_ABS_TLS)) {
                ri--; continue;
            }
            uint8_t *r = file + rela_off + ri * 8u;
            xg_put32(r, (uint32_t)(text_va + f->off));
            xg_put32(r + 4, 8u);
        }
        for (uint32_t i = 0; i < agg->nptr; i++, ri++) {
            uint8_t *r = file + rela_off + ri * 8u;
            xg_put32(r, (uint32_t)(rw_va + agg->ptr[i].off));
            xg_put32(r + 4, 8u);
        }
    }
    uint8_t *dyn = file + data_off + dynamic_rel;
    uint32_t dv[12][2]; unsigned di = 0;
    dv[di][0] = 1; dv[di++][1] = needed_off;
    if (shared) { dv[di][0] = 14; dv[di++][1] = soname_off; }
    dv[di][0] = 4; dv[di++][1] = (uint32_t)hash_va;
    dv[di][0] = 5; dv[di++][1] = (uint32_t)dynstr_va;
    dv[di][0] = 6; dv[di++][1] = (uint32_t)dynsym_va;
    dv[di][0] = 10; dv[di++][1] = dlen;
    dv[di][0] = 11; dv[di++][1] = 16;
    if (shared) {
        dv[di][0] = 17; dv[di++][1] = (uint32_t)rela_va; /* DT_REL */
        dv[di][0] = 18; dv[di++][1] = rela_size;
        dv[di][0] = 19; dv[di++][1] = 8;
        dv[di][0] = 22; dv[di++][1] = 0; /* DT_TEXTREL */
    } else {
        dv[di][0] = 7; dv[di++][1] = (uint32_t)rela_va;
        dv[di][0] = 8; dv[di++][1] = rela_size;
        dv[di][0] = 9; dv[di++][1] = 12;
    }
    dv[di][0] = 0; dv[di++][1] = 0;
    for (unsigned i = 0; i < ndyn && i < di; i++) {
        xg_put32(dyn + i * 8u, dv[i][0]);
        xg_put32(dyn + i * 8u + 4, dv[i][1]);
    }
    #define PH32(p_, type_, flags_, off_, va_, fsz_, msz_, al_) do { \
        uint8_t *_p = (p_); memset(_p, 0, 32); \
        xg_put32(_p + 0, (type_)); xg_put32(_p + 4, (off_)); \
        xg_put32(_p + 8, (uint32_t)(va_)); xg_put32(_p + 12, (uint32_t)(va_)); \
        xg_put32(_p + 16, (fsz_)); xg_put32(_p + 20, (msz_)); \
        xg_put32(_p + 24, (flags_)); xg_put32(_p + 28, (al_)); \
    } while (0)
    uint8_t *ph = file + 52; unsigned phi = 0;
    if (shared) {
        PH32(ph + phi++ * 32, 1, 5, 0, base, rx_end, xg_align(rx_end, X86_PE_SECTION), X86_PE_SECTION);
        PH32(ph + phi++ * 32, 1, 6, data_off, rw_va, rw_file_size, rw_memsz, X86_PE_SECTION);
        PH32(ph + phi++ * 32, 2, 6, data_off + dynamic_rel, dynamic_va, dynamic_size, dynamic_size, 4);
    } else {
        PH32(ph + phi++ * 32, 3, 4, interp_off, base + interp_off, interp_size, interp_size, 1);
        PH32(ph + phi++ * 32, 1, 5, 0, base, rx_end, xg_align(rx_end, X86_PE_SECTION), X86_PE_SECTION);
        PH32(ph + phi++ * 32, 1, 6, data_off, rw_va, rw_file_size, rw_memsz, X86_PE_SECTION);
        PH32(ph + phi++ * 32, 2, 6, data_off + dynamic_rel, dynamic_va, dynamic_size, dynamic_size, 4);
    }
    if (has_tls) PH32(ph + phi++ * 32, 7, 4, tls_file_off, tls_va, agg->tls_size, agg->tls_size, 16);
    PH32(ph + phi++ * 32, 0x6474e551u, 6, 0, 0, 0, 0, 16);
    #undef PH32
    static const uint8_t ident[16] = {0x7f, 'E', 'L', 'F', 1, 1, 1, 0};
    memcpy(file, ident, 7);
    file[7] = cf_elf_osabi_byte();
    xg_put16(file + 16, shared ? 3 : 2);
    xg_put16(file + 18, 3);
    xg_put32(file + 20, 1);
    xg_put32(file + 24, shared ? 0 : (uint32_t)entry_va);
    xg_put32(file + 28, 52);
    xg_put32(file + 32, 0);
    xg_put32(file + 36, 0);
    xg_put16(file + 40, 52);
    xg_put16(file + 42, 32);
    xg_put16(file + 44, phnum);
    xg_put16(file + 46, 40);
    xg_put16(file + 48, 0);
    xg_put16(file + 50, 0);
    FILE *out = fopen(path, "wb");
    bool ok = out && fwrite(file, 1, (size_t)file_size, out) == (size_t)file_size &&
              fclose(out) == 0;
    if (!ok) fprintf(stderr, "cfabric: cannot write '%s'\n", path);
    free(file); free(dynstr); free(name_off); free(exp_name_off); free(im); free(exports);
    free(tls_dynidx);
    return ok ? 0 : 1;
}


int cf_x86_write_elf_executable(const char *path) {
    X86Agg agg;
    if (xg_single_agg(&agg)) { xg_free(&agg); return 1; }
    int rc = xg_elf32_write(&agg, path, false, NULL);
    xg_free(&agg);
    return rc;
}

int cf_x86_write_elf_shared(const char *path, const char *soname) {
    X86Agg agg;
    if (xg_single_agg(&agg)) { xg_free(&agg); return 1; }
    int rc = xg_elf32_write(&agg, path, true, soname);
    xg_free(&agg);
    return rc;
}

int cf_x86_link_elf_files(const char *const *paths, int count, const char *out_path, bool shared) {
    if (count <= 0) cf_die(0, "--link requires at least one input file");
    X86Agg agg;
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
        if (!src) { fprintf(stderr, "%s\n", g_cf.last_err); xg_free(&agg); g_cf.cli_flags = saved; return 1; }
        cf_frontend_compile(CF_LANG_C, src, paths[i]);
        if (xg_snapshot_unit(&agg)) { xg_free(&agg); g_cf.cli_flags = saved; return 1; }
    }
    g_cf.cli_flags = saved;
    int rc = xg_select_definitions(&agg) || xg_elf32_write(&agg, out_path, shared, out_path);
    xg_free(&agg);
    if (rc == 0) chmod(out_path, 0755);
    return rc;
}
