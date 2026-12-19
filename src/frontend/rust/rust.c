#include "internal.h"
#include "diag.h"
#include "cfabric_ir.h"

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

void rust_compile_pipeline(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    cf_micro_diag_set_source("rust", path, source);
    RsModule mod;
    rs_module_init(&mod);
    rs_set_parse_path(path);
    rs_parse_program(source, path, &mod);
    rs_mono_module(&mod);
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
