#include "c_synth_internal.h"
#include "policy.h"
#include "rt_core.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "dos_runtime_unit.inc"

static bool load_object_batch(void *context) {
    (void)context;
    return cf_load_object_batch();
}

static int compile_c_impl(const char *src, bool generated_source, bool check_overflow, bool analyze);

/* The 8086/MS-DOS runtime is compiled into the program's translation unit
 * when the source names one of the libc entry points it provides. */
static bool source_names(const char *src, const char *name) {
    size_t n = strlen(name);
    for (const char *p = src; (p = strstr(p, name)) != NULL; p += n) {
        bool start = p == src || !((p[-1] >= 'a' && p[-1] <= 'z') ||
                                   (p[-1] >= 'A' && p[-1] <= 'Z') ||
                                   (p[-1] >= '0' && p[-1] <= '9') || p[-1] == '_');
        char c = p[n];
        bool end = !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9') || c == '_');
        if (start && end) return true;
    }
    return false;
}

static char *dos_runtime_for(const char *src) {
    if (g_cf.target_arch != ARCH_I8086) return NULL;
    static const struct {
        const char *macro;
        const char *names[32];
    } groups[] = {
        { "CF_DOS_NEED_FMT", { "printf", "vprintf", "sprintf", "vsprintf", "snprintf", "vsnprintf", NULL } },
        { "CF_DOS_NEED_FILE", { "fopen", "fclose", "fread", "fwrite", "fgetc", "fputc", "fgets",
                                "fputs", "feof", "ferror", "clearerr", "fflush", "fseek", "ftell",
                                "rewind", "remove", "rename", "stdin", "stdout", "stderr",
                                "fprintf", "vfprintf", NULL } },
        { "CF_DOS_NEED_STR", { "strlen", "strcpy", "strncpy", "strcat", "strncat", "strcmp", "strncmp",
                               "strchr", "strrchr", "strstr", "memcpy", "memmove", "memset", "memcmp", "memchr", NULL } },
        { "CF_DOS_NEED_CTYPE", { "isdigit", "islower", "isupper", "isalpha", "isalnum", "isspace", "isblank",
                                 "iscntrl", "isprint", "isgraph", "ispunct", "isxdigit", "tolower", "toupper", NULL } },
        { "CF_DOS_NEED_ALLOC", { "malloc", "free", "calloc", "realloc", NULL } },
        { "CF_DOS_NEED_ATOI", { "atoi", NULL } },
        { "CF_DOS_NEED_ATOL", { "atol", NULL } },
        { "CF_DOS_NEED_QSORT", { "qsort", NULL } },
        { "CF_DOS_NEED_RAND", { "srand", "rand", NULL } },
        { "CF_DOS_NEED_ABORT", { "abort", NULL } },
    };
    bool need_alloc = false;
    bool need_any = false;
    bool need_fmt = false;
    for (size_t g = 0; g < sizeof(groups) / sizeof(groups[0]); g++) {
        bool used = false;
        for (size_t i = 0; groups[g].names[i]; i++)
            if (source_names(src, groups[g].names[i])) { used = true; break; }
        if (used) {
            need_any = true;
            if (!strcmp(groups[g].macro, "CF_DOS_NEED_ALLOC")) need_alloc = true;
        }
    }
    if (source_names(src, "fprintf") || source_names(src, "vfprintf")) need_fmt = true;
    if (!need_any) return NULL;
    char *text = malloc(strlen(s_dos_runtime_unit) + 512);
    if (!text) cf_die(0, "cannot allocate the DOS runtime source");
    size_t used = 0;
    for (size_t g = 0; g < sizeof(groups) / sizeof(groups[0]); g++) {
        bool on = false;
        if (need_alloc && !strcmp(groups[g].macro, "CF_DOS_NEED_STR")) on = true;
        if (need_fmt && !strcmp(groups[g].macro, "CF_DOS_NEED_FMT")) on = true;
        for (size_t i = 0; !on && groups[g].names[i]; i++)
            if (source_names(src, groups[g].names[i])) on = true;
        if (on) used += (size_t)snprintf(text + used, 512 - used, "#define %s 1\n", groups[g].macro);
    }
    strcpy(text + used, s_dos_runtime_unit);
    return text;
}

/* A LOWERED capability is C in the catalog, appended to the program before it is
 * lexed so both become one translation unit: the frontend then compiles the body
 * into ordinary netlist cores, and the same body reaches native and RTL. */
static int compile_c(const char *src, bool generated_source, bool check_overflow, bool analyze) {
    if (generated_source) return compile_c_impl(src, true, check_overflow, analyze);
    char *bodies = cf_rt_cap_lowered_text(src);
    char *dos_rt = dos_runtime_for(src);
    if (!bodies && !dos_rt) return compile_c_impl(src, false, check_overflow, analyze);
    size_t length = strlen(src);
    size_t extra1 = bodies ? strlen(bodies) : 0;
    size_t extra2 = dos_rt ? strlen(dos_rt) : 0;
    char *combined = malloc(length + extra1 + extra2 + 3);
    if (!combined) cf_die(0, "cannot allocate the lowered capability source");
    memcpy(combined, src, length);
    size_t used = length;
    combined[used++] = '\n';
    if (bodies) {
        memcpy(combined + used, bodies, extra1);
        used += extra1;
        combined[used++] = '\n';
    }
    if (dos_rt) {
        memcpy(combined + used, dos_rt, extra2);
        used += extra2;
    }
    combined[used] = '\0';
    int rc = compile_c_impl(combined, false, check_overflow, analyze);
    free(combined);
    free(bodies);
    free(dos_rt);
    return rc;
}

static int compile_c_impl(const char *src, bool generated_source, bool check_overflow, bool analyze) {
    int64_t t0 = analyze ? 0 : cf_now_ns();
    int trace_phase = cf_safe_getenv("CF_LINK_TRACE") != NULL;
    int trace_step  = cf_safe_getenv("CF_JIT_TRACE") != NULL;
    (void)trace_phase; /* only used by the aarch64 object pipeline */

    if (trace_step) fprintf(stderr, "[step] lex\n");
    cf_lex_and_preprocess(src, !generated_source);
    int64_t t_lex = analyze ? 0 : cf_now_ns();
#if CF_FRONTEND_CHECKED_C
    if (g_cf.cli_flags & CLI_CHECKED) {
        cf_synth_checked_c();
        return cf_codegen(t0, t_lex, cf_now_ns());
    }
#endif
#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
    uint32_t lex_strings = g_cf.str_used;
    if (cf_batches_object_ir()) cf_arm64_object_pipeline_begin(trace_phase, true);
#endif
    if (trace_step) fprintf(stderr, "[step] synth\n");
    cf_synth_program(check_overflow, generated_source);
    if (analyze) return 0;
    int64_t t_synth = cf_now_ns();
    if (cf_batches_object_ir()) {
#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
        bool from_source = cf_arm64_object_source_active();
        bool emitted = cf_arm64_object_pipeline_finish();
        if (!emitted && from_source) {
            g_cf.str_used = lex_strings;
            cf_arm64_object_pipeline_begin(trace_phase, false);
            cf_synth_program(check_overflow, generated_source);
            t_synth = cf_now_ns();
            emitted = cf_arm64_object_pipeline_finish();
        }
        if (emitted) {
            g_cf.compile_ns = cf_now_ns() - t0;
            if (trace_phase)
                fprintf(stderr, "[phase] lex %.2f synth %.2f backend wait and merge %.2f ms\n",
                        (double)(t_lex - t0) / 1e6, (double)(t_synth - t_lex) / 1e6,
                        (double)(g_cf.compile_ns - (t_synth - t0)) / 1e6);
            return 0;
        }
#endif
        return cf_codegen_object_batches(t0, t_lex, t_synth, load_object_batch, NULL);
    }
    return cf_codegen(t0, t_lex, t_synth);
}

/* Template-batch parent: lex + Pass A only (no codegen, no Pass B),
 * leaving the registries/token state for forked children to inherit;
 * each child computes Pass B over template+TU bodies exactly as a
 * standalone compile would. */
int cf_synth_only_pipeline(const char *src) {
    cf_lex_and_preprocess(src, true);
    cf_synth_program_decls_only();
    return 0;
}

/* Apply one per-TU define spec ("NAME" or "NAME=VAL") in a batch child. */
void cf_batch_apply_define(const char *spec) {
    const char *eq = strchr(spec, '=');
    if (eq) {
        cf_pp_define_macro(cf_str(spec, (size_t)(eq - spec)),
                           cf_str_cstr(eq + 1), NULL, -1, false, false);
    } else {
        cf_pp_define_macro(cf_str_cstr(spec), CF_STR_LIT("1"), NULL, -1, false, false);
    }
}

int cf_compile_pipeline(const char *src) {
    return compile_c(src, false, (g_cf.cli_flags & CLI_OVERFLOW) != 0, false);
}

int cf_compile_generated_c(const char *src, bool check_overflow) {
    return compile_c(src, true, check_overflow, false);
}

#ifndef CF_EMBED
/* Analysis uses the ordinary preprocessor and semantic IR, not the backend. */
int cf_analyze_c(const char *src) {
    return compile_c(src, false, false, true);
}
#endif
