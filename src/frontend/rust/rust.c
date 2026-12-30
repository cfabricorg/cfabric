#include "internal.h"
#include "diag.h"
#include "driver.h"
#include "cfabric_ir.h"
#include <stdlib.h>

/* First-class Rust frontend entry point (CF_FRONTEND_RUST).
 * Lowers the typed, borrow-checked, folded AST directly to netlist IR
 * via rs_lower_module().
 */
void rust_set_crate_graph_path(const char *path) {
    rs_set_crate_graph_path(path);
}

void rust_set_cfg(const char *const *specs, size_t count) {
    rs_set_cfg_specs(specs, count);
}

void rust_set_test_mode(int enabled) {
    rs_set_test_mode(enabled);
}

void rust_set_part(int index, int count) {
    rs_set_part(index, count);
}

static char **s_env_dep_names;
static size_t s_env_dep_count;
static size_t s_env_dep_cap;

void rs_env_dep_reset(void) {
    for (size_t i = 0; i < s_env_dep_count; i++) free(s_env_dep_names[i]);
    free(s_env_dep_names);
    s_env_dep_names = NULL;
    s_env_dep_count = 0;
    s_env_dep_cap = 0;
}

void rs_env_dep_record(const char *name) {
    const char *depfile = getenv("CF_RUST_ENV_DEPFILE");
    if (!depfile || !*depfile || !name || !*name) return;
    for (size_t i = 0; i < s_env_dep_count; i++)
        if (!strcmp(s_env_dep_names[i], name)) return;
    if (s_env_dep_count == s_env_dep_cap) {
        size_t cap = s_env_dep_cap ? s_env_dep_cap * 2 : 8;
        char **grown = (char **)realloc(s_env_dep_names, cap * sizeof(*grown));
        if (!grown) return;
        s_env_dep_names = grown;
        s_env_dep_cap = cap;
    }
    size_t len = strlen(name);
    char *copy = (char *)malloc(len + 1);
    if (!copy) return;
    memcpy(copy, name, len + 1);
    s_env_dep_names[s_env_dep_count++] = copy;
}

void rs_env_dep_write(void) {
    const char *depfile = getenv("CF_RUST_ENV_DEPFILE");
    if (!depfile || !*depfile || !s_env_dep_count) return;
    FILE *f = fopen(depfile, "a");
    if (!f) return;
    for (size_t i = 0; i < s_env_dep_count; i++)
        fprintf(f, "%s\n", s_env_dep_names[i]);
    fclose(f);
}

static void rust_check_cleanup(RsModule *mod) {
    rs_module_free(mod);
    cf_micro_diag_clear_source();
    cf_diag_clear_context();
}

void rust_compile_pipeline(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    rs_env_dep_reset();
    cf_micro_diag_set_source("rust", path, source);
    RsModule mod;
    rs_module_init(&mod);
    rs_set_parse_path(path);
    cf_diag_set_context("parse", path, NULL);
    const char *tr9 = getenv("CF_RUST_TRACE");
    if (tr9 && *tr9) { fprintf(stderr, "TRACE parse-start %s\n", path); fflush(stderr); }
    rs_parse_program(source, path, &mod);
    rs_env_dep_write();
    const char *dump_ast = getenv("CF_RUST_DUMP_AST");
    if (dump_ast && *dump_ast) {
        rs_ast_dump(&mod, stdout);
        fflush(stdout);
    }
    if (tr9 && *tr9) { fprintf(stderr, "TRACE parse-done\n"); fflush(stderr); }
    if (cf_driver_should_stop(CF_STAGE_PARSE)) {
        rust_check_cleanup(&mod);
        return;
    }
    cf_diag_set_phase("resolve");
    rs_mono_module(&mod);
    if (tr9 && *tr9) { fprintf(stderr, "TRACE mono-done\n"); fflush(stderr); }
    if (cf_driver_should_stop(CF_STAGE_RESOLVE)) {
        rust_check_cleanup(&mod);
        return;
    }
    cf_diag_set_context("check", path, NULL);
    bool stop_check = cf_driver_should_stop(CF_STAGE_CHECK);
    if (rs_check_cache_active() && !mod.test_mode) {
        /* cfpkg check mode: run per-crate frontend analysis so completed
         * dependency crates can be cached as trusted. No machine-code lowering
         * is needed for a check-only invocation. */
        rs_check_module_begin(&mod);
        int crate_count = rs_module_crate_count();
        for (int ci = 0; ci < crate_count; ci++) {
            int crate = rs_module_crate_order(ci);
            if (crate < 0 || rs_crate_trusted(crate)) continue;
            rs_check_crate(&mod, crate);
            rs_borrow_check_crate(&mod, crate);
            rs_fold_crate(&mod, crate);
            if (!cf_driver_filter_active())
                rs_report_crate_done(crate);
        }
        if (stop_check) {
            rust_check_cleanup(&mod);
            return;
        }
        int64_t checked = cf_now_ns();
        cf_reset_ir();
        g_cf.str_used = 0;
        g_cf.diagnostic_file = path;
        rs_module_free(&mod);
        cf_micro_diag_clear_source();
        cf_diag_clear_context();
        cf_diag_set_context("codegen", path, NULL);
        cf_codegen(start, checked, cf_now_ns());
        return;
    }
    rs_check_module(&mod);
    rs_borrow_check_module(&mod);
    rs_fold_module(&mod);
    if (stop_check) {
        rust_check_cleanup(&mod);
        return;
    }
    int64_t checked = cf_now_ns();

    cf_diag_set_context("lower", path, NULL);
    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.diagnostic_file = path;
    const char *meta_out = getenv("CF_RUST_META_OUT");
    if (meta_out && *meta_out) rs_emit_crate_metadata(&mod, meta_out);
    rs_lower_module(&mod, path);
    rs_module_free(&mod);
    cf_micro_diag_clear_source();
    if (cf_driver_should_stop(CF_STAGE_LOWER)) {
        cf_diag_clear_context();
        return;
    }
    cf_diag_set_context("codegen", path, NULL);
    cf_codegen(start, checked, cf_now_ns());
    cf_diag_clear_context();
}
