#include "internal.h"
#include "diag.h"
#include "cfabric_ir.h"
#include <string.h>

/* First-class Rust frontend entry point (CF_FRONTEND_RUST).
 * Reuses the Jenga rs_ blocks (lex -> parse -> check -> fold -> emit_c)
 * and hands the exact-width C99 to cf_compile_pipeline() so native JIT,
 * object output, and --verilog HLS all share the same verified pipeline.
 * Phase B2 can swap rs_emit_c() for a direct netlist IR lowerer (rs_lower.c).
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
    cf_micro_diag_set_source("rust", path, source);

    MicroBuf out;
    mb_init(&out);
    if (strstr(source, "cf_q") != NULL) {
        mb_emit_hls_fixedpoint_helpers(&out);
    }

    RsModule mod;
    rs_module_init(&mod);
    rs_set_parse_path(path);
    rs_parse_program(source, path, &mod);
    rs_mono_module(&mod);
    rs_check_module(&mod);
    rs_borrow_check_module(&mod);
    rs_fold_module(&mod);
    rs_emit_c(&mod, &out);
    rs_module_free(&mod);

    cf_micro_diag_clear_source();
    cf_compile_pipeline(out.data);
    mb_free(&out);
}
