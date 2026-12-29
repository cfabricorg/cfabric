/* ============================================================================
 * CFabric — Windows x64 PE32+ image writer
 *
 * Emits a self-contained console executable whose only runtime dependencies
 * are the Windows system DLLs (ucrtbase.dll and kernel32.dll).  CFabric emits
 * absolute addresses, so the image uses a fixed image base and no base
 * relocations; all layout-dependent addresses are patched after section RVAs
 * are known.  Extern calls go through one six-byte import thunk per symbol:
 *     jmp qword ptr [rip + iat_slot]
 * ============================================================================ */
#include "cfabric_ir.h"
#include "x64_imports.h"
#include "policy.h"
#include "arch/object.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PE_IMAGE_BASE       0x140000000ULL
#define PE_SECTION_ALIGN    0x1000u
#define PE_FILE_ALIGN       0x200u
#define PE_TEXT_RVA         0x1000u
#define PE_HEADERS_SIZE     0x400u

typedef struct {
    const char  *name;
    const char  *dll;
    uint32_t     thunk_off;             /* offset within .text */
    uint32_t     iat_off;               /* offset within .data */
    uint32_t     ilt_off;               /* offset within .rdata */
    uint32_t     hint_off;              /* offset within .rdata */
} PeImport;

typedef struct {
    PeImport imports[X64_MAX_IMPORTS];
    uint32_t count;
} PeImports;

static PeImports s_imports;
static X64Imports s_names;

static uint32_t align_up(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

static const char *win_export_name(const char *name) {
    /* UCRT uses underscored names for a few POSIX-flavoured entry points. */
    if (!strcmp(name, "stat"))        return "_stat64";
    if (!strcmp(name, "fstat"))       return "_fstat64";
    if (!strcmp(name, "lstat"))       return "_stat64";
    if (!strcmp(name, "mkdir"))       return "_mkdir";
    if (!strcmp(name, "chmod"))       return "_chmod";
    if (!strcmp(name, "unlink"))      return "_unlink";
    if (!strcmp(name, "strdup"))      return "_strdup";
    if (!strcmp(name, "strcasecmp"))  return "_stricmp";
    if (!strcmp(name, "strncasecmp")) return "_strnicmp";
    if (!strcmp(name, "errno"))       return "_errno";
    if (!strcmp(name, "gmtime_s"))    return "_gmtime64_s";
    if (!strcmp(name, "localtime_s")) return "_localtime64_s";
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

static const char *win_dll_name(const char *export_name) {
    if (win_kernel32_export(export_name))
        return "kernel32.dll";
    /* Wine's UCRT currently exports printf-family entry points as stubs.
     * msvcrt.dll is present on every supported Windows release and implements
     * them, so opt into it for local Wine test runs.  The normal output keeps
     * the modern UCRT import set. */
    if (cf_safe_getenv("CF_WIN_MSVCRT")) {
        /* The whole stdio family, not just printf: UCRT FILE locking/TLS
         * is only initialized by CRT startup, which CFabric PE images
         * never run, so ucrtbase stdio faults on first use.  msvcrt's
         * implementations initialize lazily and work without it. */
        if (!strcmp(export_name, "printf") || !strcmp(export_name, "puts") ||
            !strcmp(export_name, "putchar") || !strcmp(export_name, "getchar") ||
            !strcmp(export_name, "snprintf") || !strcmp(export_name, "sprintf") ||
            !strcmp(export_name, "atexit") ||
            !strcmp(export_name, "sscanf") || !strcmp(export_name, "fscanf") ||
            !strcmp(export_name, "scanf") ||
            !strcmp(export_name, "vsnprintf") || !strcmp(export_name, "vsprintf") ||
            !strcmp(export_name, "vprintf") || !strcmp(export_name, "fprintf") ||
            !strcmp(export_name, "vfprintf") || !strcmp(export_name, "fputs") ||
            !strcmp(export_name, "fputc") || !strcmp(export_name, "fgetc") ||
            !strcmp(export_name, "fgets") || !strcmp(export_name, "fputs") ||
            !strcmp(export_name, "perror") || !strcmp(export_name, "freopen") ||
            !strcmp(export_name, "getc") || !strcmp(export_name, "fread") ||
            !strcmp(export_name, "fwrite") || !strcmp(export_name, "fclose") ||
            !strcmp(export_name, "fflush") || !strcmp(export_name, "fseek") ||
            !strcmp(export_name, "ftell") || !strcmp(export_name, "feof") ||
            !strcmp(export_name, "ferror") || !strcmp(export_name, "clearerr") ||
            !strcmp(export_name, "ungetc") || !strcmp(export_name, "rewind") ||
            !strcmp(export_name, "setvbuf") || !strcmp(export_name, "_fdopen") ||
            !strcmp(export_name, "_fileno") || !strcmp(export_name, "_cinit") ||
            !strcmp(export_name, "fopen") || !strcmp(export_name, "freopen") ||
            !strcmp(export_name, "tmpfile") || !strcmp(export_name, "time") ||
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

static uint64_t s_text_va, s_data_va, s_string_va;
static uint32_t s_text_rva, s_data_rva, s_string_rva;

static uint64_t win_import_thunk_va(const char *source_name) {
    int idx = x64_import_find(&s_names, win_export_name(source_name));
    if (idx < 0) cf_die(0, "Windows image: no import for '%s'", source_name);
    return s_text_va + s_imports.imports[idx].thunk_off;
}

static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static void write_section_header(uint8_t *p, const char *name, uint32_t vsize,
                                 uint32_t rva, uint32_t raw_size, uint32_t raw_off,
                                 uint32_t characteristics) {
    memset(p, 0, 40);
    memcpy(p, name, strlen(name) > 8 ? 8 : strlen(name));
    put32(p + 8,  vsize);
    put32(p + 12, rva);
    put32(p + 16, raw_size);
    put32(p + 20, raw_off);
    put32(p + 36, characteristics);
}

static FILE *open_output(const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) cf_die(0, "cannot create '%s'", path);
    return f;
}

static void write_padded(FILE *f, const uint8_t *data, uint32_t size) {
    if (size && fwrite(data, 1, size, f) != size) cf_die(0, "short write to Windows image");
    cf_write_zeros(f, align_up(size, PE_FILE_ALIGN) - size);
}

typedef struct {
    uint32_t start, vmsize, raw_size;
} PeDataSec;

typedef struct {
    uint32_t start;      /* page-aligned RVA of first byte of this block */
    uint32_t raw_end;    /* end of last nonzero byte in this block */
} PeDataRun;

/* Split a huge .data image into a handful of PE sections.  A section can map
 * more virtual memory than it stores on disk; the loader zero-fills the tail.
 * We keep small zero gaps inline, and turn every larger gap into the
 * zero-filled tail of the preceding section.  This preserves a fully mapped
 * .data range while avoiding hundreds of megabytes of sparse file data and
 * staying under the PE header's 4 KiB / ~96-section practical limit. */
static uint32_t pe_scan_data_sections(const uint8_t *data, uint32_t size,
                                      PeDataSec *out, uint32_t max) {
    const uint32_t page = PE_SECTION_ALIGN;
    const uint32_t inline_gap = 64u * 1024u;
    const uint32_t max_blocks = max > 2 ? max - 1 : max; /* leave header room */
    if (!size) return 0;

    uint32_t pages = (size + page - 1u) / page;
    PeDataRun *runs = malloc((size_t)pages * sizeof(*runs));
    if (!runs) cf_die(0, "cannot allocate Windows image section map");
    uint32_t nruns = 0;

    for (uint32_t p = 0; p < pages; p++) {
        uint32_t lo = p * page;
        uint32_t hi = lo + page < size ? lo + page : size;
        uint32_t last = hi;
        while (last > lo && data[last - 1] == 0) last--;
        if (last == lo) continue;
        if (!nruns) {
            /* The first section covers RVA 0, including any leading BSS. */
            runs[0].start = 0;
            runs[0].raw_end = last;
            nruns = 1;
            continue;
        }
        uint32_t prev_end = align_up(runs[nruns - 1].raw_end, page);
        if (lo >= prev_end && lo - prev_end <= inline_gap) {
            runs[nruns - 1].raw_end = last;
        } else {
            runs[nruns].start = lo;
            runs[nruns].raw_end = last;
            nruns++;
        }
    }

    if (!nruns) {
        out[0].start = 0;
        out[0].vmsize = align_up(size, PE_SECTION_ALIGN);
        out[0].raw_size = 0;
        free(runs);
        return 1;
    }

    /* If an unusual image still has too many blocks for the PE header, merge
     * the smallest virtual gaps until it fits. */
    while (nruns > max_blocks) {
        uint32_t best = 0;
        uint32_t best_gap = UINT32_MAX;
        for (uint32_t i = 0; i + 1 < nruns; i++) {
            uint32_t gap = runs[i + 1].start - align_up(runs[i].raw_end, page);
            if (gap < best_gap) { best_gap = gap; best = i; }
        }
        runs[best].raw_end = runs[best + 1].raw_end;
        if (best + 2 < nruns)
            memmove(&runs[best + 1], &runs[best + 2],
                    (size_t)(nruns - best - 2) * sizeof(*runs));
        nruns--;
    }

    for (uint32_t i = 0; i < nruns; i++) {
        uint32_t next = i + 1 < nruns ? runs[i + 1].start : size;
        out[i].start = runs[i].start;
        out[i].vmsize = next - runs[i].start;
        out[i].raw_size = runs[i].raw_end - runs[i].start;
    }
    free(runs);
    return nruns;
}

typedef struct {
    uint8_t *buf;
    uint32_t size, cursor, base, alignment;
    bool active;
} PeTlsData;

static void pe_tls_begin(void *ctx, const GlobalVar *var, bool initialized) {
    PeTlsData *d = ctx;
    (void)initialized;
    d->active = var->thread_local;
    if (d->active && var->alignment > d->alignment)
        d->alignment = var->alignment;
    d->cursor = d->base + var->data_off;
}
static void pe_tls_zeros(void *ctx, uint32_t count) {
    PeTlsData *d = ctx;
    if (!d->active) return;
    if (d->cursor + count > d->size) {
        uint32_t cap = d->size ? d->size : 64;
        while (cap < d->cursor + count) cap *= 2;
        uint8_t *p = realloc(d->buf, cap);
        if (!p) cf_die(0, "cannot allocate PE TLS template");
        memset(p + d->size, 0, cap - d->size);
        d->buf = p; d->size = cap;
    }
    d->cursor += count;
}
static void pe_tls_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    PeTlsData *d = ctx;
    if (!d->active) return;
    uint32_t at = d->cursor;
    pe_tls_zeros(ctx, count);
    if (bytes) memcpy(d->buf + at, bytes, count);
}
static void pe_tls_pointer(void *ctx, const GlobalInit *init) {
    PeTlsData *d = ctx;
    if (!d->active) return;
    (void)init;
    cf_die(0, "pointer initializers in Windows PE TLS variables are not supported yet");
}
static const CfObjectGlobals pe_tls_writer = {
    pe_tls_begin, pe_tls_zeros, pe_tls_bytes, pe_tls_pointer, NULL, NULL
};

/* Windows links run serially. Capture each unit before the frontend
 * replaces its globals, including when the final unit has no TLS. */
static PeTlsData s_pe_tls;

static uint32_t pe_tls_characteristics(void) {
    uint32_t alignment = s_pe_tls.alignment;
    if (alignment > 8192 || (alignment & (alignment - 1)))
        cf_die(0, "unsupported PE TLS alignment");
    uint32_t code = 5; /* minimum 16 bytes */
    while ((1u << (code - 1)) < alignment) code++;
    return code << 20;
}

void cf_pe_x64_snapshot_tls(uint32_t base) {
    if (!base) {
        free(s_pe_tls.buf);
        memset(&s_pe_tls, 0, sizeof(s_pe_tls));
    }
    s_pe_tls.base = base;
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        if (!g_cf.globals[i].thread_local || g_cf.globals[i].replacement) continue;
        if (!cf_object_write_globals(&s_pe_tls, &pe_tls_writer))
            cf_die(0, "cannot build Windows PE TLS template");
        break;
    }
}

static int win_import_sort(const void *ap, const void *bp) {
    const PeImport *a = ap, *b = bp;
    int d = strcmp(a->dll, b->dll);
    if (d) return d;
    return strcmp(a->name, b->name);
}

static void win_collect_imports(bool executable) {
    cf_x64_collect_imports(&s_names, win_export_name);
    if (executable) {
        x64_import_add(&s_names, "ExitProcess");
        /* The entry stub tokenizes GetCommandLineA itself (the UCRT
         * __p___argc/__p___argv accessors fault without CRT startup). */
        x64_import_add(&s_names, "GetCommandLineA");
    }
    s_imports.count = s_names.count;
    for (uint32_t i = 0; i < s_names.count; i++) {
        const char *name = s_names.names[i];
        s_imports.imports[i] = (PeImport){.name = name, .dll = win_dll_name(name)};
    }
    qsort(s_imports.imports, s_imports.count, sizeof(PeImport), win_import_sort);
    /* Thunk indices follow DLL order, not first reference order. */
    memset(&s_names, 0, sizeof(s_names));
    bool trace = cf_safe_getenv("CF_WIN_IMPORT_TRACE") != NULL;
    for (uint32_t i = 0; i < s_imports.count; i++) {
        const PeImport *imp = &s_imports.imports[i];
        x64_import_add(&s_names, imp->name);
        if (trace) fprintf(stderr, "[win] %s!%s [%u]\n", imp->dll, imp->name, i);
    }
}

int cf_pe_x64_write(const char *path, bool linked) {
    uint32_t entry_jit_off;
    uint32_t n_inits;
    if (linked) {
        entry_jit_off = cf_link_entry_offset();
        n_inits = cf_link_init_count();
    } else {
        if (g_cf.main_core_id < 0) cf_die(0, "--exe requires main()");
        entry_jit_off = g_cf.cores[g_cf.main_core_id].jit_offset;
        n_inits = g_cf.init_core_id >= 0 ? 1u : 0u;
    }
    if (entry_jit_off == UINT32_MAX) cf_die(0, "--exe requires main()");
    if (g_cf.str_used > 0xFFFFFFFFu || g_cf.data_used > 0xFFFFFFFFu)
        cf_die(0, "Windows image sections are too large");
    uint32_t data_used = linked ? cf_link_data_end() : g_cf.data_used;
    if (!linked) cf_pe_x64_snapshot_tls(0);
    bool has_tls = s_pe_tls.buf != NULL;

    win_collect_imports(true);

    /* --- .text layout ---------------------------------------------------- */
    uint32_t code_size = align_up(g_cf.jit_len, 16u);
    uint32_t thunk_off = code_size;
    uint32_t thunk_size = s_imports.count * 6u;
    uint32_t entry_off = align_up(thunk_off + thunk_size, 16u);
    /* Tokenizer stub below needs ~300 bytes; over-allocate harmlessly. */
    uint32_t entry_size = align_up(320u + n_inits * 5u, 16u);
    uint32_t text_size = align_up(entry_off + entry_size, 16u);

    s_text_rva = PE_TEXT_RVA;
    s_text_va  = PE_IMAGE_BASE + s_text_rva;

    /* --- .rdata layout --------------------------------------------------- */
    uint32_t rdata_off = 0;
    /* Strings are first so OP_STR_ADDR can use string_rva + imm directly. */
    uint32_t strings_off = rdata_off;
    if (!linked) rdata_off += g_cf.str_used;
    rdata_off = align_up(rdata_off, 4);

    uint32_t dll_name_off[8] = {0};
    uint32_t dll_count = 0;
    const char *dll_names[8] = {NULL};
    for (uint32_t i = 0; i < s_imports.count; i++) {
        bool seen = false;
        for (uint32_t d = 0; d < dll_count; d++)
            if (!strcmp(dll_names[d], s_imports.imports[i].dll)) seen = true;
        if (!seen && dll_count < 8) dll_names[dll_count++] = s_imports.imports[i].dll;
    }
    for (uint32_t d = 0; d < dll_count; d++) {
        dll_name_off[d] = rdata_off;
        rdata_off += (uint32_t)strlen(dll_names[d]) + 1;
        rdata_off = align_up(rdata_off, 4);
    }

    /* Hint/name entries and ILTs. */
    for (uint32_t d = 0; d < dll_count; d++) {
        uint32_t first = 0, count = 0;
        for (uint32_t i = 0; i < s_imports.count; i++) {
            if (strcmp(s_imports.imports[i].dll, dll_names[d])) continue;
            if (!count) first = i;
            s_imports.imports[i].hint_off = rdata_off;
            /* Two-byte hint, then the NUL-terminated export name. */
            rdata_off += (uint32_t)strlen(s_imports.imports[i].name) + 3;
            rdata_off = align_up(rdata_off, 2);
            count++;
        }
        rdata_off = align_up(rdata_off, 8);
        for (uint32_t i = first; i < first + count; i++)
            s_imports.imports[i].ilt_off = rdata_off + (i - first) * 8u;
        rdata_off += (count + 1u) * 8u;
        rdata_off = align_up(rdata_off, 8);
    }

    uint32_t desc_off = rdata_off;
    rdata_off += (dll_count + 1u) * 20u;
    uint32_t rdata_size = align_up(rdata_off, 4);
    s_string_rva = align_up(s_text_rva + text_size, PE_SECTION_ALIGN);
    s_string_va  = PE_IMAGE_BASE + s_string_rva;

    /* --- .data layout ---------------------------------------------------- */
    uint32_t data_off = 0;
    uint32_t globals_off = data_off;
    data_off += data_used;
    data_off = align_up(data_off, 8);
    uint32_t iat_off = data_off;
    for (uint32_t d = 0; d < dll_count; d++) {
        uint32_t count = 0;
        for (uint32_t i = 0; i < s_imports.count; i++)
            if (!strcmp(s_imports.imports[i].dll, dll_names[d])) {
                s_imports.imports[i].iat_off = data_off + count * 8u;
                count++;
            }
        data_off += (count + 1u) * 8u;
    }
    /* Entry-stub command-line buffers: 32K copy buffer + 1024-entry argv. */
    uint32_t cmdline_off = data_off;
    data_off += 0xA040u;
    uint32_t data_size = align_up(data_off, 16u);
    s_data_rva = align_up(s_string_rva + rdata_size, PE_SECTION_ALIGN);
    s_data_va  = PE_IMAGE_BASE + s_data_rva;

    uint32_t tls_raw = has_tls ? align_up(data_used, 16u) : 0u;
    uint32_t tls_index_off = tls_raw;
    uint32_t tls_dir_off = align_up(tls_raw + 4u, 8u);
    uint32_t tls_size = has_tls ? align_up(tls_dir_off + 40u, 16u) : 0u;
    uint32_t tls_rva = has_tls ? align_up(s_data_rva + data_size, PE_SECTION_ALIGN) : 0u;
    uint32_t image_size = align_up(has_tls ? tls_rva + tls_size : s_data_rva + data_size,
                                   PE_SECTION_ALIGN);

    /* --- Fill .text ------------------------------------------------------ */
    uint8_t *text = calloc(1, text_size ? text_size : 1);
    uint8_t *rdata = calloc(1, rdata_size ? rdata_size : 1);
    uint8_t *data = calloc(1, data_size ? data_size : 1);
    uint8_t *tls = has_tls ? calloc(1, tls_size ? tls_size : 1) : NULL;
    if (!text || !rdata || !data || (has_tls && !tls))
        cf_die(0, "cannot allocate Windows image buffers");

    /* Populate .data before scanning it for sparse sections below. */
    if (data_used) memcpy(data + globals_off, g_cf.data_arena, data_used);
    for (uint32_t i = 0; i < s_imports.count; i++) {
        /* Initial IAT contents mirror the ILT. */
        put64(data + s_imports.imports[i].iat_off,
              (uint64_t)(s_string_rva + s_imports.imports[i].hint_off));
    }
    (void)iat_off;

    PeDataSec dsecs[80];
    uint32_t ndsec = pe_scan_data_sections(data, data_size, dsecs, 80);

    /* Assign thunk offsets before patching extern references. */
    for (uint32_t i = 0; i < s_imports.count; i++)
        s_imports.imports[i].thunk_off = thunk_off + i * 6u;

    /* The JIT slab was switched to RX after compile; patching layout-dependent
     * immediates needs it writable again. */
    cf_fabric_write_enable();
    cf_x64_patch_image(s_text_va, s_data_va, s_string_va, linked, win_import_thunk_va);
    if (has_tls) {
        uint64_t index_va = PE_IMAGE_BASE + tls_rva + tls_index_off;
        for (uint32_t i = 0; i < cf_x64_fixup_count(); i++) {
            uint32_t poff, kind, target;
            cf_x64_fixup_get(i, &poff, &kind, &target);
            if (kind != CF_X64_FIX_TLS_INDEX) continue;
            int32_t disp = (int32_t)((int64_t)index_va - (int64_t)(s_text_va + poff + 4u));
            memcpy(g_cf.jit_buf + poff, &disp, 4);
        }
    }
    memcpy(text, g_cf.jit_buf, g_cf.jit_len);
    cf_fabric_exec_enable();

    /* Import thunks: jmp qword ptr [rip + iat_slot]. */
    for (uint32_t i = 0; i < s_imports.count; i++) {
        PeImport *imp = &s_imports.imports[i];
        uint8_t *p = text + imp->thunk_off;
        p[0] = 0xFF; p[1] = 0x25;
        uint64_t slot_va = s_data_va + imp->iat_off;
        int32_t rel = (int32_t)(slot_va - (s_text_va + imp->thunk_off + 6u));
        put32(p + 2, (uint32_t)rel);
    }

    /* Entry stub: tokenize GetCommandLineA into .data buffers (32K copy
     * buffer + 1024-entry argv), run global initializers, call
     * main(argc, argv), then ExitProcess.  Kept free of CRT startup
     * dependencies: the UCRT __p___argc/__p___argv accessors fault when
     * called without _cinit having run, and a deep stack frame for the
     * buffers corrupted Wine's exit path.  Only caller-saved registers
     * are used, matching the original shallow stub frame. */
    {
        enum { L_TOP, L_ADV, L_COPY, L_TOGGLE, L_NORMAL, L_LITERAL, L_TOKEND, L_ENDSTR, L_DONE, L_NLABELS };
        uint32_t label_pos[L_NLABELS];
        struct { uint32_t at; int label; } fixups[32];
        int nfix = 0;
        for (int i = 0; i < L_NLABELS; i++) label_pos[i] = 0xffffffffu;
        uint8_t *p = text + entry_off;
        uint32_t w = 0;
#define STUB_JMP32(op1, op2, lab) \
    do { \
        if (op2 >= 0) p[w++] = (uint8_t)op2; \
        p[w++] = (uint8_t)op1; \
        fixups[nfix].at = w; \
        fixups[nfix].label = (lab); \
        nfix++; \
        put32(p + w, 0); \
        w += 4; \
    } while (0)
        p[w++] = 0x48; p[w++] = 0x83; p[w++] = 0xEC; p[w++] = 0x28; /* sub rsp,0x28 */
        if (n_inits) {
            for (uint32_t ii = 0; ii < n_inits; ii++) {
                p[w++] = 0xE8;
                uint32_t init_off = linked ? cf_link_init_at(ii)
                                           : g_cf.cores[g_cf.init_core_id].jit_offset;
                int32_t rel_init = (int32_t)(s_text_va + init_off -
                                             (s_text_va + entry_off + w + 4u));
                put32(p + w, (uint32_t)rel_init); w += 4;
            }
        }
        {
            int cmd_idx = x64_import_find(&s_names, "GetCommandLineA");
            if (cmd_idx < 0) cf_die(0, "Windows image: missing GetCommandLineA import");
            p[w++] = 0xE8; /* call GetCommandLineA */
            int32_t rel_c = (int32_t)(s_text_va + s_imports.imports[cmd_idx].thunk_off -
                                      (s_text_va + entry_off + w + 4u));
            put32(p + w, (uint32_t)rel_c); w += 4;
        }
        p[w++] = 0x49; p[w++] = 0x89; p[w++] = 0xC0;       /* mov r8,rax (src) */
        p[w++] = 0x48; p[w++] = 0xBF;
        { uint64_t bva = s_data_va + cmdline_off; memcpy(p + w, &bva, 8); } w += 8; /* mov rdi,copybuf */
        p[w++] = 0x49; p[w++] = 0xB9;
        { uint64_t ava = s_data_va + cmdline_off + 0x8000u; memcpy(p + w, &ava, 8); } w += 8; /* mov r9,argv */
        p[w++] = 0x45; p[w++] = 0x31; p[w++] = 0xD2;       /* xor r10d,r10d (argc) */
        p[w++] = 0x45; p[w++] = 0x31; p[w++] = 0xDB;       /* xor r11d,r11d (inquote) */
        label_pos[L_TOP] = w;
        p[w++] = 0x41; p[w++] = 0x8A; p[w++] = 0x00;       /* mov al,[r8] */
        p[w++] = 0x3C; p[w++] = 0x20;                      /* cmp al,' ' */
        STUB_JMP32(0x84, 0x0F, L_ADV);                     /* je L_ADV */
        p[w++] = 0x3C; p[w++] = 0x09;                      /* cmp al,9 */
        STUB_JMP32(0x84, 0x0F, L_ADV);                     /* je L_ADV */
        p[w++] = 0x84; p[w++] = 0xC0;                      /* test al,al */
        STUB_JMP32(0x84, 0x0F, L_DONE);                    /* jz L_DONE */
        p[w++] = 0x49; p[w++] = 0x89; p[w++] = 0x39;       /* mov [r9],rdi */
        p[w++] = 0x49; p[w++] = 0x83; p[w++] = 0xC1; p[w++] = 0x08; /* add r9,8 */
        p[w++] = 0x41; p[w++] = 0xFF; p[w++] = 0xC2;       /* inc r10d */
        p[w++] = 0x41; p[w++] = 0x81; p[w++] = 0xFA;
        put32(p + w, 1024); w += 4;                        /* cmp r10d,1024 */
        STUB_JMP32(0x83, 0x0F, L_DONE);                    /* jae L_DONE */
        label_pos[L_COPY] = w;
        p[w++] = 0x41; p[w++] = 0x8A; p[w++] = 0x00;       /* mov al,[r8] */
        p[w++] = 0x84; p[w++] = 0xC0;                      /* test al,al */
        STUB_JMP32(0x84, 0x0F, L_ENDSTR);                  /* jz L_ENDSTR */
        p[w++] = 0x3C; p[w++] = 0x22;                      /* cmp al,'"' */
        STUB_JMP32(0x84, 0x0F, L_TOGGLE);                  /* je L_TOGGLE */
        p[w++] = 0x3C; p[w++] = 0x5C;                      /* cmp al,'\\' */
        STUB_JMP32(0x85, 0x0F, L_NORMAL);                  /* jne L_NORMAL */
        p[w++] = 0x41; p[w++] = 0x80; p[w++] = 0x78; p[w++] = 0x01; p[w++] = 0x22; /* cmp byte [r8+1],'"' */
        STUB_JMP32(0x85, 0x0F, L_NORMAL);                  /* jne L_NORMAL */
        p[w++] = 0xB0; p[w++] = 0x22;                      /* mov al,'"' */
        p[w++] = 0x88; p[w++] = 0x07;                      /* mov [rdi],al */
        p[w++] = 0x48; p[w++] = 0xFF; p[w++] = 0xC7;       /* inc rdi */
        p[w++] = 0x49; p[w++] = 0x83; p[w++] = 0xC0; p[w++] = 0x02; /* add r8,2 */
        STUB_JMP32(0xE9, -1, L_COPY);                      /* jmp L_COPY */
        label_pos[L_TOGGLE] = w;
        p[w++] = 0x41; p[w++] = 0x83; p[w++] = 0xF3; p[w++] = 0x01; /* xor r11d,1 */
        p[w++] = 0x49; p[w++] = 0xFF; p[w++] = 0xC0;       /* inc r8 */
        STUB_JMP32(0xE9, -1, L_COPY);                      /* jmp L_COPY */
        label_pos[L_NORMAL] = w;
        p[w++] = 0x45; p[w++] = 0x85; p[w++] = 0xDB;       /* test r11d,r11d */
        STUB_JMP32(0x85, 0x0F, L_LITERAL);                 /* jnz L_LITERAL */
        p[w++] = 0x3C; p[w++] = 0x20;                      /* cmp al,' ' */
        STUB_JMP32(0x84, 0x0F, L_TOKEND);                  /* je L_TOKEND */
        p[w++] = 0x3C; p[w++] = 0x09;                      /* cmp al,9 */
        STUB_JMP32(0x84, 0x0F, L_TOKEND);                  /* je L_TOKEND */
        label_pos[L_LITERAL] = w;
        p[w++] = 0x88; p[w++] = 0x07;                      /* mov [rdi],al */
        p[w++] = 0x48; p[w++] = 0xFF; p[w++] = 0xC7;       /* inc rdi */
        p[w++] = 0x49; p[w++] = 0xFF; p[w++] = 0xC0;       /* inc r8 */
        STUB_JMP32(0xE9, -1, L_COPY);                      /* jmp L_COPY */
        label_pos[L_TOKEND] = w;
        p[w++] = 0xC6; p[w++] = 0x07; p[w++] = 0x00;       /* mov byte [rdi],0 */
        p[w++] = 0x48; p[w++] = 0xFF; p[w++] = 0xC7;       /* inc rdi */
        p[w++] = 0x49; p[w++] = 0xFF; p[w++] = 0xC0;       /* inc r8 */
        STUB_JMP32(0xE9, -1, L_TOP);                       /* jmp L_TOP */
        label_pos[L_ADV] = w;
        p[w++] = 0x49; p[w++] = 0xFF; p[w++] = 0xC0;       /* inc r8 */
        STUB_JMP32(0xE9, -1, L_TOP);                       /* jmp L_TOP */
        label_pos[L_ENDSTR] = w;
        p[w++] = 0xC6; p[w++] = 0x07; p[w++] = 0x00;       /* mov byte [rdi],0 */
        p[w++] = 0x48; p[w++] = 0xFF; p[w++] = 0xC7;       /* inc rdi */
        label_pos[L_DONE] = w;
        p[w++] = 0x49; p[w++] = 0xC7; p[w++] = 0x01;
        put32(p + w, 0); w += 4;                           /* mov qword [r9],0 */
        p[w++] = 0x44; p[w++] = 0x89; p[w++] = 0xD1;       /* mov ecx,r10d */
        p[w++] = 0x48; p[w++] = 0xBA;
        { uint64_t ava = s_data_va + cmdline_off + 0x8000u; memcpy(p + w, &ava, 8); } w += 8; /* mov rdx,argv */
        p[w++] = 0xE8;                                     /* call main */
        int32_t rel_main = (int32_t)(s_text_va + entry_jit_off -
                                     (s_text_va + entry_off + w + 4u));
        put32(p + w, (uint32_t)rel_main); w += 4;
        p[w++] = 0x89; p[w++] = 0xC1;                      /* mov ecx,eax */
        /* No add rsp,0x28: ExitProcess is called with the entry frame
         * still allocated, matching the original stub's stack alignment
         * at the call (restoring rsp here misaligns ExitProcess). */
        p[w++] = 0xE8;                                     /* call ExitProcess */
        int exit_idx = x64_import_find(&s_names, "ExitProcess");
        if (exit_idx < 0) cf_die(0, "Windows image: missing ExitProcess import");
        int32_t rel_exit = (int32_t)(s_text_va + s_imports.imports[exit_idx].thunk_off -
                                     (s_text_va + entry_off + w + 4u));
        put32(p + w, (uint32_t)rel_exit); w += 4;
        p[w++] = 0xCC;                                     /* int3 */
        for (int i = 0; i < nfix; i++)
            put32(p + fixups[i].at,
                  (uint32_t)(int32_t)((int64_t)label_pos[fixups[i].label] -
                                      (int64_t)(fixups[i].at + 4u)));
#undef STUB_JMP32
    }

    /* --- Fill .rdata ----------------------------------------------------- */
    if (!linked && g_cf.str_used)
        memcpy(rdata + strings_off, g_cf.str_pool, g_cf.str_used);

    for (uint32_t d = 0; d < dll_count; d++) {
        memcpy(rdata + dll_name_off[d], dll_names[d], strlen(dll_names[d]) + 1);
        uint32_t first = UINT32_MAX, count = 0;
        for (uint32_t i = 0; i < s_imports.count; i++) {
            if (strcmp(s_imports.imports[i].dll, dll_names[d])) continue;
            if (first == UINT32_MAX) first = i;
            count++;
            memcpy(rdata + s_imports.imports[i].hint_off + 2,
                   s_imports.imports[i].name, strlen(s_imports.imports[i].name) + 1);
            put64(rdata + s_imports.imports[i].ilt_off,
                  (uint64_t)(s_string_rva + s_imports.imports[i].hint_off));
        }
        put64(rdata + s_imports.imports[first].ilt_off + (uint64_t)count * 8u, 0);
    }

    for (uint32_t d = 0; d < dll_count; d++) {
        uint32_t first = UINT32_MAX;
        for (uint32_t i = 0; i < s_imports.count; i++) {
            if (strcmp(s_imports.imports[i].dll, dll_names[d])) continue;
            if (first == UINT32_MAX) first = i;
        }
        uint8_t *desc = rdata + desc_off + d * 20u;
        put32(desc + 0,  s_string_rva + s_imports.imports[first].ilt_off);
        put32(desc + 4,  0);
        put32(desc + 8,  0);
        put32(desc + 12, s_string_rva + dll_name_off[d]);
        put32(desc + 16, s_data_rva + s_imports.imports[first].iat_off);
    }

    /* --- Fill .tls ------------------------------------------------------ */
    if (has_tls) {
        memcpy(tls, s_pe_tls.buf, data_used < s_pe_tls.size ? data_used : s_pe_tls.size);
        put32(tls + tls_index_off, 0); /* module index written lazily by loader */
        put64(tls + tls_dir_off + 0, PE_IMAGE_BASE + tls_rva);
        put64(tls + tls_dir_off + 8, PE_IMAGE_BASE + tls_rva + data_used);
        put64(tls + tls_dir_off + 16, PE_IMAGE_BASE + tls_rva + tls_index_off);
        put64(tls + tls_dir_off + 24, 0);  /* AddressOfCallBacks */
        put32(tls + tls_dir_off + 32, 0);  /* SizeOfZeroFill */
        put32(tls + tls_dir_off + 36, pe_tls_characteristics());
    }

    /* --- PE headers ------------------------------------------------------ */
    uint32_t text_raw = align_up(text_size, PE_FILE_ALIGN);
    uint32_t rdata_raw = align_up(rdata_size, PE_FILE_ALIGN);
    uint32_t data_raw_total = 0;
    for (uint32_t i = 0; i < ndsec; i++)
        data_raw_total += align_up(dsecs[i].raw_size, PE_FILE_ALIGN);
    uint32_t tls_raw_file = has_tls ? align_up(tls_size, PE_FILE_ALIGN) : 0u;
    uint32_t nsec = 2u + ndsec + (has_tls ? 1u : 0u);
    uint32_t headers_size = align_up(0x44u + 20u + 240u + nsec * 40u, PE_FILE_ALIGN);
    if (headers_size < PE_HEADERS_SIZE) headers_size = PE_HEADERS_SIZE;
    if (headers_size > 0x1000u) cf_die(0, "Windows PE header table too large");
    uint32_t text_raw_off = headers_size;
    uint32_t rdata_raw_off = text_raw_off + text_raw;
    uint32_t data_raw_off = rdata_raw_off + rdata_raw;
    uint32_t tls_raw_off = data_raw_off + data_raw_total;

    uint8_t *header = calloc(1, headers_size);
    if (!header) cf_die(0, "cannot allocate Windows PE headers");
    header[0] = 'M'; header[1] = 'Z';
    put32(header + 0x3C, 0x40);
    memcpy(header + 0x40, "PE\0\0", 4);

    uint8_t *coff = header + 0x44;
    put16(coff + 0, 0x8664);          /* IMAGE_FILE_MACHINE_AMD64 */
    put16(coff + 2, (uint16_t)nsec);  /* NumberOfSections */
    put16(coff + 16, 240);            /* SizeOfOptionalHeader */
    put16(coff + 18, 0x0022);         /* EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE */

    uint8_t *opt = coff + 20;
    put16(opt + 0, 0x20B);            /* PE32+ */
    opt[2] = 1;                       /* MajorLinkerVersion */
    put32(opt + 4, text_raw);         /* SizeOfCode */
    put32(opt + 8, rdata_raw + data_raw_total + tls_raw_file); /* SizeOfInitializedData */
    put32(opt + 12, 0);
    put32(opt + 16, s_text_rva + entry_off); /* AddressOfEntryPoint */
    put32(opt + 20, s_text_rva);      /* BaseOfCode */
    put64(opt + 24, PE_IMAGE_BASE);
    put32(opt + 32, PE_SECTION_ALIGN);
    put32(opt + 36, PE_FILE_ALIGN);
    put16(opt + 40, 6);               /* MajorOperatingSystemVersion */
    put16(opt + 48, 6);               /* MajorSubsystemVersion */
    put32(opt + 56, image_size);
    put32(opt + 60, headers_size);
    put32(opt + 64, 0);               /* CheckSum */
    put16(opt + 68, 3);               /* IMAGE_SUBSYSTEM_WINDOWS_CUI */
    put16(opt + 70, 0);               /* DllCharacteristics: no ASLR */
    put64(opt + 72, 0x100000);        /* SizeOfStackReserve */
    put64(opt + 80, 0x1000);          /* SizeOfStackCommit */
    put64(opt + 88, 0x100000);        /* SizeOfHeapReserve */
    put64(opt + 96, 0x1000);          /* SizeOfHeapCommit */
    put32(opt + 104, 0);              /* LoaderFlags */
    put32(opt + 108, 16);             /* NumberOfRvaAndSizes */
    uint8_t *dirs = opt + 112;
    if (dll_count) {
        put32(dirs + 8, s_string_rva + desc_off);  /* Import Table RVA */
        put32(dirs + 12, (dll_count + 1u) * 20u);
    }
    if (has_tls) {
        put32(dirs + 9 * 8 + 0, tls_rva + tls_dir_off); /* TLS Table RVA */
        put32(dirs + 9 * 8 + 4, 40);                    /* TLS Table size */
    }

    uint8_t *sec = header + 0x44 + 20 + 240;
    write_section_header(sec, ".text", text_size, s_text_rva, text_raw, text_raw_off, 0x60000020);
    write_section_header(sec + 40, ".rdata", rdata_size, s_string_rva, rdata_raw, rdata_raw_off, 0x40000040);
    uint32_t dat_raw_cur = data_raw_off;
    for (uint32_t i = 0; i < ndsec; i++) {
        char nm[16]; /* ".data" plus a decimal uint32_t and the terminator */
        if (i == 0) snprintf(nm, sizeof(nm), ".data");
        else snprintf(nm, sizeof(nm), ".data%u", i);
        uint32_t rs = align_up(dsecs[i].raw_size, PE_FILE_ALIGN);
        write_section_header(sec + 80u + i * 40u, nm, dsecs[i].vmsize,
                             s_data_rva + dsecs[i].start, rs, dat_raw_cur,
                             dsecs[i].raw_size ? 0xC0000040u : 0xC0000080u);
        dat_raw_cur += rs;
    }
    if (has_tls)
        write_section_header(sec + 80u + ndsec * 40u, ".tls", tls_size, tls_rva,
                             tls_raw_file, tls_raw_off, 0xC0000040);

    FILE *f = open_output(path);
    if (fwrite(header, 1, headers_size, f) != headers_size)
        cf_die(0, "short write to '%s'", path);
    write_padded(f, text, text_size);
    write_padded(f, rdata, rdata_size);
    for (uint32_t i = 0; i < ndsec; i++)
        write_padded(f, data + dsecs[i].start, dsecs[i].raw_size);
    if (has_tls) write_padded(f, tls, tls_size);
    if (fclose(f) != 0) cf_die(0, "cannot finish '%s'", path);

    free(header);
    free(text);
    free(rdata);
    free(data);
    free(tls);
    free(s_pe_tls.buf);
    memset(&s_pe_tls, 0, sizeof(s_pe_tls));
    return 0;
}

typedef struct {
    char name[CF_IDENT_SIZE];
    uint64_t rva;
} PeExport;

static int pe_export_cmp(const void *ap, const void *bp) {
    return strcmp(((const PeExport *)ap)->name, ((const PeExport *)bp)->name);
}

static int pe_compare_rva(const void *ap, const void *bp) {
    uint32_t a = *(const uint32_t *)ap, b = *(const uint32_t *)bp;
    return (a > b) - (a < b);
}

/* Windows x64 DLL: one PE image exporting every non-static function/global. */
int cf_pe_x64_write_dll(const char *path, bool linked) {
    if (!linked) cf_pe_x64_snapshot_tls(0);
    if (g_cf.str_used > 0xFFFFFFFFu || g_cf.data_used > 0xFFFFFFFFu)
        cf_die(0, "Windows DLL sections are too large");
    uint32_t data_used = linked ? cf_link_data_end() : g_cf.data_used;
    uint32_t n_inits = linked ? cf_link_init_count() : (g_cf.init_core_id >= 0 ? 1u : 0u);
    bool has_tls = s_pe_tls.buf != NULL;
    win_collect_imports(false);
    uint32_t import_count = s_imports.count;

    uint32_t link_syms = linked ? cf_link_sym_count() : 0;
    uint32_t export_cap = linked ? link_syms + 1 :
                          g_cf.core_count + g_cf.global_count + 1;
    PeExport *exports = calloc(export_cap ? export_cap : 1, sizeof(*exports));
    if (!exports) cf_die(0, "cannot allocate Windows exports");
    uint32_t nexp = 0;
    if (linked) {
        for (uint32_t i = 0; i < link_syms; i++) {
            char name[CF_IDENT_SIZE];
            int is_code = 0;
            uint32_t value = 0;
            if (!cf_link_symbol_selected(i)) continue;
            uint32_t body = 0;
            cf_link_sym_get(i, name, sizeof(name), &is_code, &value, &body);
            if (!is_code && body) continue; /* TLS extent, not ordinary data */
            if (!name[0] || !strncmp(name, "__cf_", 5) || nexp >= export_cap) continue;
            snprintf(exports[nexp].name, CF_IDENT_SIZE, "%s", name);
            exports[nexp].rva = is_code ? value : (0x80000000ULL | value);
            nexp++;
        }
    } else {
        for (uint32_t i = 0; i < g_cf.core_count; i++) {
            const IPCore *core = &g_cf.cores[i];
            if (!core->is_defined || core->is_static || core->extern_inline || core->jit_offset >= g_cf.jit_len) continue;
            if (!strncmp(core->name, "__cf_", 5)) continue;
            if (nexp >= export_cap) break;
            snprintf(exports[nexp].name, CF_IDENT_SIZE, "%s", core->name);
            exports[nexp].rva = core->jit_offset;
            nexp++;
        }
        for (uint32_t i = 0; i < g_cf.global_count; i++) {
            const GlobalVar *var = &g_cf.globals[i];
            if (var->replacement || var->is_static || var->thread_local || !strncmp(var->name, "__cf_", 5)) continue;
            if (nexp >= export_cap) break;
            snprintf(exports[nexp].name, CF_IDENT_SIZE, "%s", var->name);
            exports[nexp].rva = 0x80000000ULL | var->data_off; /* data marker */
            nexp++;
        }
    }
    qsort(exports, nexp, sizeof(*exports), pe_export_cmp);

    /* --- .text ------------------------------------------------------------ */
    uint32_t code_size = align_up(g_cf.jit_len, 16u);
    uint32_t thunk_off = code_size;
    uint32_t thunk_size = import_count * 6u;
    uint32_t entry_off = align_up(thunk_off + thunk_size, 16u);
    uint32_t entry_size = align_up(23u + n_inits * 5u, 16u);
    uint32_t text_size = align_up(entry_off + entry_size, 16u);
    s_text_rva = PE_TEXT_RVA;
    s_text_va = PE_IMAGE_BASE + s_text_rva;

    /* --- .rdata strings and imports -------------------------------------- */
    uint32_t rdata_off = 0;
    uint32_t strings_off = 0;
    if (!linked) rdata_off += g_cf.str_used;
    rdata_off = align_up(rdata_off, 4);
    uint32_t dll_name_off[8] = {0};
    uint32_t dll_count = 0;
    const char *dll_names[8] = {NULL};
    for (uint32_t i = 0; i < import_count; i++) {
        bool seen = false;
        for (uint32_t d = 0; d < dll_count; d++)
            if (!strcmp(dll_names[d], s_imports.imports[i].dll)) seen = true;
        if (!seen && dll_count < 8) dll_names[dll_count++] = s_imports.imports[i].dll;
    }
    for (uint32_t d = 0; d < dll_count; d++) {
        dll_name_off[d] = rdata_off;
        rdata_off += (uint32_t)strlen(dll_names[d]) + 1;
        rdata_off = align_up(rdata_off, 4);
    }
    for (uint32_t d = 0; d < dll_count; d++) {
        uint32_t first = 0, count = 0;
        for (uint32_t i = 0; i < import_count; i++) {
            if (strcmp(s_imports.imports[i].dll, dll_names[d])) continue;
            if (!count) first = i;
            s_imports.imports[i].hint_off = rdata_off;
            rdata_off += (uint32_t)strlen(s_imports.imports[i].name) + 3;
            rdata_off = align_up(rdata_off, 2);
            count++;
        }
        rdata_off = align_up(rdata_off, 8);
        for (uint32_t i = first; i < first + count; i++)
            s_imports.imports[i].ilt_off = rdata_off + (i - first) * 8u;
        rdata_off += (count + 1u) * 8u;
        rdata_off = align_up(rdata_off, 8);
    }
    uint32_t desc_off = rdata_off;
    rdata_off += (dll_count + 1u) * 20u;
    rdata_off = align_up(rdata_off, 4);

    /* Export directory, arrays, names and module name. */
    uint32_t exp_off = rdata_off;
    rdata_off += 40u;
    uint32_t eat_off = rdata_off;
    rdata_off += nexp * 4u;
    uint32_t enpt_off = rdata_off;
    rdata_off += nexp * 4u;
    uint32_t eot_off = rdata_off;
    rdata_off += nexp * 2u;
    rdata_off = align_up(rdata_off, 4);
    uint32_t exp_name_off = rdata_off;
    const char *module_name = strrchr(path, '/');
    module_name = module_name ? module_name + 1 : path;
    rdata_off += (uint32_t)strlen(module_name) + 1;
    rdata_off = align_up(rdata_off, 4);
    uint32_t *ename_off = calloc(nexp ? nexp : 1, sizeof(*ename_off));
    if (!ename_off) cf_die(0, "cannot allocate Windows export names");
    for (uint32_t i = 0; i < nexp; i++) {
        ename_off[i] = rdata_off;
        rdata_off += (uint32_t)strlen(exports[i].name) + 1;
        rdata_off = align_up(rdata_off, 2);
    }
    uint32_t rdata_size = align_up(rdata_off, 4);
    s_string_rva = align_up(s_text_rva + text_size, PE_SECTION_ALIGN);
    s_string_va = PE_IMAGE_BASE + s_string_rva;

    /* --- .data ------------------------------------------------------------ */
    uint32_t data_off = 0;
    uint32_t globals_off = data_off;
    data_off += data_used;
    data_off = align_up(data_off, 8);
    for (uint32_t d = 0; d < dll_count; d++) {
        uint32_t count = 0;
        for (uint32_t i = 0; i < import_count; i++)
            if (!strcmp(s_imports.imports[i].dll, dll_names[d])) {
                s_imports.imports[i].iat_off = data_off + count * 8u;
                count++;
            }
        data_off += (count + 1u) * 8u;
    }
    uint32_t data_size = align_up(data_off, 16u);
    s_data_rva = align_up(s_string_rva + rdata_size, PE_SECTION_ALIGN);
    s_data_va = PE_IMAGE_BASE + s_data_rva;

    uint32_t tls_raw_size = has_tls ? align_up(data_used, 16u) : 0u;
    uint32_t tls_index_off = tls_raw_size;
    uint32_t tls_dir_off = align_up(tls_raw_size + 4u, 8u);
    uint32_t tls_size = has_tls ? align_up(tls_dir_off + 40u, 16u) : 0u;
    uint32_t tls_rva = has_tls ? align_up(s_data_rva + data_size, PE_SECTION_ALIGN) : 0u;

    /* Base relocations for every absolute image address embedded in code. */
    uint32_t nfix = cf_x64_fixup_count();
    uint32_t *rel_locs = malloc((nfix + 4u) * sizeof(*rel_locs));
    if (!rel_locs) cf_die(0, "cannot allocate relocations");
    uint32_t nrel = 0;
    for (uint32_t i = 0; i < nfix; i++) {
        uint32_t poff, kind, tid;
        cf_x64_fixup_get(i, &poff, &kind, &tid);
        if (!(kind == 3 || kind == 5 || kind == 6 || kind == 7 || kind == 8)) continue;
        if (poff + 8 > g_cf.jit_len) continue;
        rel_locs[nrel++] = s_text_rva + poff;
    }
    if (has_tls) {
        rel_locs[nrel++] = tls_rva + tls_dir_off;
        rel_locs[nrel++] = tls_rva + tls_dir_off + 8u;
        rel_locs[nrel++] = tls_rva + tls_dir_off + 16u;
    }
    /* Fixups normally arrive in address order. Sort only on inversion. */
    for (uint32_t i = 1; i < nrel; i++) {
        if (rel_locs[i - 1] <= rel_locs[i]) continue;
        qsort(rel_locs, nrel, sizeof(*rel_locs), pe_compare_rva);
        break;
    }
    uint32_t unique = 0;
    for (uint32_t i = 0; i < nrel; i++)
        if (!unique || rel_locs[i] != rel_locs[unique - 1]) rel_locs[unique++] = rel_locs[i];
    nrel = unique;
    uint32_t reloc_rva = align_up(has_tls ? tls_rva + tls_size : s_data_rva + data_size,
                                  PE_SECTION_ALIGN);
    uint32_t reloc_pages = 0;
    for (uint32_t i = 0; i < nrel; ) {
        uint32_t page = rel_locs[i] >> 12;
        uint32_t j = i;
        while (j < nrel && (rel_locs[j] >> 12) == page) j++;
        uint32_t entries = j - i;
        reloc_pages += 8u + align_up(entries * 2u, 4u);
        i = j;
    }
    uint32_t reloc_size = rel_locs && nrel ? reloc_pages : 0;
    uint32_t image_end = has_tls ? tls_rva + tls_size : s_data_rva + data_size;
    uint32_t image_size = align_up((reloc_size ? reloc_rva + reloc_size : image_end), PE_SECTION_ALIGN);
    uint8_t *reloc_buf = calloc(reloc_size ? reloc_size : 1, 1);
    if (!reloc_buf) cf_die(0, "cannot allocate relocation buffer");
    {
        uint32_t pos = 0;
        for (uint32_t i = 0; i < nrel; ) {
            uint32_t page = rel_locs[i] >> 12;
            uint32_t j = i;
            while (j < nrel && (rel_locs[j] >> 12) == page) j++;
            uint32_t entries = j - i;
            uint32_t block = 8u + align_up(entries * 2u, 4u);
            put32(reloc_buf + pos, page << 12);
            put32(reloc_buf + pos + 4, block);
            for (uint32_t k = 0; k < entries; k++)
                put16(reloc_buf + pos + 8 + k * 2,
                      (uint16_t)((10u << 12) | (rel_locs[i + k] & 0xfffu)));
            pos += block;
            i = j;
        }
    }
    free(rel_locs);

    /* Resolve export RVAs now that section RVAs and data layout are known. */
    for (uint32_t i = 0; i < nexp; i++) {
        if (exports[i].rva & 0x80000000ULL)
            exports[i].rva = s_data_rva + globals_off + (exports[i].rva & 0x7fffffffULL);
        else
            exports[i].rva = s_text_rva + exports[i].rva;
    }

    uint8_t *text = calloc(1, text_size ? text_size : 1);
    uint8_t *rdata = calloc(1, rdata_size ? rdata_size : 1);
    uint8_t *data = calloc(1, data_size ? data_size : 1);
    uint8_t *tls = has_tls ? calloc(1, tls_size ? tls_size : 1) : NULL;
    if (!text || !rdata || !data || (has_tls && !tls))
        cf_die(0, "cannot allocate Windows DLL buffers");
    for (uint32_t i = 0; i < import_count; i++)
        s_imports.imports[i].thunk_off = thunk_off + i * 6u;

    cf_fabric_write_enable();
    cf_x64_patch_image(s_text_va, s_data_va, s_string_va, linked, win_import_thunk_va);
    if (has_tls) {
        uint64_t index_va = PE_IMAGE_BASE + tls_rva + tls_index_off;
        for (uint32_t i = 0; i < cf_x64_fixup_count(); i++) {
            uint32_t poff, kind, target;
            cf_x64_fixup_get(i, &poff, &kind, &target);
            if (kind != CF_X64_FIX_TLS_INDEX) continue;
            int32_t disp = (int32_t)((int64_t)index_va - (int64_t)(s_text_va + poff + 4u));
            memcpy(g_cf.jit_buf + poff, &disp, 4);
        }
    }
    memcpy(text, g_cf.jit_buf, g_cf.jit_len);
    cf_fabric_exec_enable();
    for (uint32_t i = 0; i < import_count; i++) {
        PeImport *imp = &s_imports.imports[i];
        uint8_t *p = text + imp->thunk_off;
        p[0] = 0xFF; p[1] = 0x25;
        uint64_t slot_va = s_data_va + imp->iat_off;
        put32(p + 2, (uint32_t)(int32_t)(slot_va - (s_text_va + imp->thunk_off + 6u)));
    }
    {
        uint8_t *p = text + entry_off;
        uint32_t w = 0;
        if (n_inits) {
            p[w++] = 0x83; p[w++] = 0xfa; p[w++] = 1; /* cmp edx, DLL_PROCESS_ATTACH */
            p[w++] = 0x0f; p[w++] = 0x85; /* jne success */
            put32(p + w, 8u + n_inits * 5u);
            w += 4;
            p[w++] = 0x48; p[w++] = 0x83; p[w++] = 0xEC; p[w++] = 0x28; /* sub rsp,0x28 */
            for (uint32_t ii = 0; ii < n_inits; ii++) {
                p[w++] = 0xE8;
                uint32_t init_off = linked ? cf_link_init_at(ii)
                                           : g_cf.cores[g_cf.init_core_id].jit_offset;
                put32(p + w, (uint32_t)((int32_t)(s_text_va + init_off -
                                                 (s_text_va + entry_off + w + 4u)))); w += 4;
            }
            p[w++] = 0x48; p[w++] = 0x83; p[w++] = 0xC4; p[w++] = 0x28; /* add rsp,0x28 */
        }
        p[w++] = 0xB8; p[w++] = 1; p[w++] = 0; p[w++] = 0; p[w++] = 0; /* mov eax,1 */
        p[w++] = 0xC3; /* ret */
    }

    if (!linked && g_cf.str_used) memcpy(rdata + strings_off, g_cf.str_pool, g_cf.str_used);
    for (uint32_t d = 0; d < dll_count; d++) {
        memcpy(rdata + dll_name_off[d], dll_names[d], strlen(dll_names[d]) + 1);
        uint32_t first = UINT32_MAX, count = 0;
        for (uint32_t i = 0; i < import_count; i++) {
            if (strcmp(s_imports.imports[i].dll, dll_names[d])) continue;
            if (first == UINT32_MAX) first = i;
            count++;
            memcpy(rdata + s_imports.imports[i].hint_off + 2,
                   s_imports.imports[i].name, strlen(s_imports.imports[i].name) + 1);
            put64(rdata + s_imports.imports[i].ilt_off,
                  (uint64_t)(s_string_rva + s_imports.imports[i].hint_off));
        }
        put64(rdata + s_imports.imports[first].ilt_off + (uint64_t)count * 8u, 0);
        uint8_t *desc = rdata + desc_off + d * 20u;
        put32(desc + 0, s_string_rva + s_imports.imports[first].ilt_off);
        put32(desc + 4, 0); put32(desc + 8, 0);
        put32(desc + 12, s_string_rva + dll_name_off[d]);
        put32(desc + 16, s_data_rva + s_imports.imports[first].iat_off);
    }
    memcpy(rdata + exp_name_off, module_name, strlen(module_name) + 1);
    uint8_t *exp = rdata + exp_off;
    put32(exp + 0, 0); put32(exp + 4, 0);
    put32(exp + 8, 0); put32(exp + 12, s_string_rva + exp_name_off);
    put32(exp + 16, 1); put32(exp + 20, nexp); put32(exp + 24, nexp);
    put32(exp + 28, s_string_rva + eat_off);
    put32(exp + 32, s_string_rva + enpt_off);
    put32(exp + 36, s_string_rva + eot_off);
    for (uint32_t i = 0; i < nexp; i++) {
        put32(rdata + eat_off + i * 4, (uint32_t)exports[i].rva);
        put32(rdata + enpt_off + i * 4, s_string_rva + ename_off[i]);
        put16(rdata + eot_off + i * 2, (uint16_t)i);
        memcpy(rdata + ename_off[i], exports[i].name, strlen(exports[i].name) + 1);
    }
    if (data_used) memcpy(data + globals_off, g_cf.data_arena, data_used);
    for (uint32_t i = 0; i < import_count; i++)
        put64(data + s_imports.imports[i].iat_off,
              (uint64_t)(s_string_rva + s_imports.imports[i].hint_off));
    if (has_tls) {
        if (s_pe_tls.buf)
            memcpy(tls, s_pe_tls.buf, data_used < s_pe_tls.size ? data_used : s_pe_tls.size);
        put32(tls + tls_index_off, 0);
        put64(tls + tls_dir_off + 0, PE_IMAGE_BASE + tls_rva);
        put64(tls + tls_dir_off + 8, PE_IMAGE_BASE + tls_rva + data_used);
        put64(tls + tls_dir_off + 16, PE_IMAGE_BASE + tls_rva + tls_index_off);
        put64(tls + tls_dir_off + 24, 0);
        put32(tls + tls_dir_off + 32, 0);
        put32(tls + tls_dir_off + 36, pe_tls_characteristics());
    }

    uint32_t text_raw = align_up(text_size, PE_FILE_ALIGN);
    uint32_t rdata_raw = align_up(rdata_size, PE_FILE_ALIGN);
    uint32_t data_raw = align_up(data_size, PE_FILE_ALIGN);
    uint32_t tls_raw = has_tls ? align_up(tls_size, PE_FILE_ALIGN) : 0u;
    uint32_t reloc_raw = align_up(reloc_size, PE_FILE_ALIGN);
    uint32_t text_raw_off = PE_HEADERS_SIZE;
    uint32_t rdata_raw_off = text_raw_off + text_raw;
    uint32_t data_raw_off = rdata_raw_off + rdata_raw;
    uint32_t tls_raw_off = data_raw_off + data_raw;
    uint32_t reloc_raw_off = tls_raw_off + tls_raw;
    uint8_t header[PE_HEADERS_SIZE];
    memset(header, 0, sizeof(header));
    header[0] = 'M'; header[1] = 'Z';
    put32(header + 0x3C, 0x40);
    memcpy(header + 0x40, "PE\0\0", 4);
    uint8_t *coff = header + 0x44;
    put16(coff + 0, 0x8664);
    put16(coff + 2, has_tls ? 5 : 4);
    put16(coff + 16, 240);
    put16(coff + 18, 0x2022); /* EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE | DLL */
    uint8_t *opt = coff + 20;
    put16(opt + 0, 0x20B);
    opt[2] = 1;
    put32(opt + 4, text_raw);
    put32(opt + 8, rdata_raw + data_raw + tls_raw + reloc_raw);
    put32(opt + 16, s_text_rva + entry_off);
    put32(opt + 20, s_text_rva);
    put64(opt + 24, PE_IMAGE_BASE);
    put32(opt + 32, PE_SECTION_ALIGN);
    put32(opt + 36, PE_FILE_ALIGN);
    put16(opt + 40, 6); put16(opt + 48, 6);
    put32(opt + 56, image_size);
    put32(opt + 60, PE_HEADERS_SIZE);
    put16(opt + 68, 3);
    put64(opt + 72, 0x100000); put64(opt + 80, 0x1000);
    put64(opt + 88, 0x100000); put64(opt + 96, 0x1000);
    put32(opt + 108, 16);
    uint8_t *dirs = opt + 112;
    put32(dirs + 0, s_string_rva + exp_off);
    put32(dirs + 4, 40u + nexp * 10u + 4u);
    if (dll_count) {
        put32(dirs + 8, s_string_rva + desc_off);
        put32(dirs + 12, (dll_count + 1u) * 20u);
    }
    if (has_tls) {
        put32(dirs + 72, tls_rva + tls_dir_off);
        put32(dirs + 76, 40);
    }
    if (reloc_size) {
        put32(dirs + 40, reloc_rva);
        put32(dirs + 44, reloc_size);
    }
    uint8_t *sec = header + 0x44 + 20 + 240;
    unsigned secidx = 0;
    write_section_header(sec + 40u * secidx++, ".text", text_size, s_text_rva, text_raw, text_raw_off, 0x60000020);
    write_section_header(sec + 40u * secidx++, ".rdata", rdata_size, s_string_rva, rdata_raw, rdata_raw_off, 0x40000040);
    write_section_header(sec + 40u * secidx++, ".data", data_size, s_data_rva, data_raw, data_raw_off, 0xC0000040);
    if (has_tls)
        write_section_header(sec + 40u * secidx++, ".tls", tls_size, tls_rva, tls_raw, tls_raw_off, 0xC0000040);
    write_section_header(sec + 40u * secidx++, ".reloc", reloc_size, reloc_rva, reloc_raw, reloc_raw_off, 0x42000040);
    FILE *f = open_output(path);
    if (fwrite(header, 1, sizeof(header), f) != sizeof(header))
        cf_die(0, "short write to '%s'", path);
    write_padded(f, text, text_size);
    write_padded(f, rdata, rdata_size);
    write_padded(f, data, data_size);
    if (has_tls) write_padded(f, tls, tls_size);
    if (reloc_size) write_padded(f, reloc_buf, reloc_size);
    if (fclose(f) != 0) cf_die(0, "cannot finish '%s'", path);
    free(text); free(rdata); free(data); free(tls);
    free(reloc_buf);
    free(s_pe_tls.buf); memset(&s_pe_tls, 0, sizeof(s_pe_tls));
    free(exports); free(ename_off);
    return 0;
}
