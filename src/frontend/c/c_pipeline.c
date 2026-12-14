#include "c_synth_internal.h"
#include "rt_core.h"

#include <stdlib.h>
#include <string.h>

static bool load_object_batch(void *context) {
    (void)context;
    return cf_load_object_batch();
}

static int compile_c_impl(const char *src, bool generated_source, bool check_overflow);

/* A LOWERED capability is C in the catalog, appended to the program before it is
 * lexed so both become one translation unit: the frontend then compiles the body
 * into ordinary netlist cores, and the same body reaches native and RTL. */
static int compile_c(const char *src, bool generated_source, bool check_overflow) {
    if (generated_source) return compile_c_impl(src, true, check_overflow);
    /* The bodies land after one more newline than the source has, which is the
     * line a diagnostic inside them should be counted from. */
    int start_line = 2;
    for (const char *p = src; *p; p++) if (*p == '\n') start_line++;
    char *bodies = cf_rt_cap_lowered_text(src, start_line);
    if (!bodies) return compile_c_impl(src, false, check_overflow);
    size_t length = strlen(src), extra = strlen(bodies);
    char *combined = malloc(length + extra + 2);
    if (!combined) cf_die(0, "cannot allocate the lowered capability source");
    memcpy(combined, src, length);
    combined[length] = '\n';
    memcpy(combined + length + 1, bodies, extra + 1);
    int rc = compile_c_impl(combined, false, check_overflow);
    free(combined);
    free(bodies);
    return rc;
}

static int compile_c_impl(const char *src, bool generated_source, bool check_overflow) {
    int64_t t0 = cf_now_ns();
    int trace_phase = getenv("CF_LINK_TRACE") != NULL;
    int trace_step  = getenv("CF_JIT_TRACE") != NULL;
    (void)trace_phase; /* only used by the aarch64 object pipeline */

    if (trace_step) fprintf(stderr, "[step] lex\n");
    cf_lex_and_preprocess(src, !generated_source);
    int64_t t_lex = cf_now_ns();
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

int cf_compile_pipeline(const char *src) {
    return compile_c(src, false, (g_cf.cli_flags & CLI_OVERFLOW) != 0);
}

int cf_compile_generated_c(const char *src, bool check_overflow) {
    return compile_c(src, true, check_overflow);
}
