#include "internal.h"
#include "diag.h"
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

void rust_compile_pipeline(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    cf_micro_diag_set_source("rust", path, source);
    RsModule mod;
    rs_module_init(&mod);
    rs_set_parse_path(path);
    const char *tr9 = getenv("CF_RUST_TRACE");
    if (tr9 && *tr9) { fprintf(stderr, "TRACE parse-start %s\n", path); fflush(stderr); }
    rs_parse_program(source, path, &mod);
    if (tr9 && *tr9) { fprintf(stderr, "TRACE parse-done\n"); fflush(stderr); }
    rs_mono_module(&mod);
    if (tr9 && *tr9) { fprintf(stderr, "TRACE mono-done\n"); fflush(stderr); }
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
            rs_report_crate_done(crate);
        }
        int64_t checked = cf_now_ns();
        cf_reset_ir();
        g_cf.str_used = 0;
        g_cf.diagnostic_file = path;
        rs_module_free(&mod);
        cf_micro_diag_clear_source();
        cf_codegen(start, checked, cf_now_ns());
        return;
    }
    rs_check_module(&mod);
    rs_borrow_check_module(&mod);
    rs_fold_module(&mod);
    int64_t checked = cf_now_ns();

    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.diagnostic_file = path;
    rs_lower_module(&mod, path);
    rs_module_free(&mod);
    cf_micro_diag_clear_source();
    cf_codegen(start, checked, cf_now_ns());
}
