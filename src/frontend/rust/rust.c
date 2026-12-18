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
void rust_compile_pipeline(const char *source, const char *path) {
    cf_micro_diag_set_source("rust", path, source);

    MicroBuf out;
    mb_init(&out);
    if (strstr(source, "cf_q") != NULL) {
        /* Fixed-point HLS helpers are emitted by micro_compile(); fall back
         * to C99 prelude + helpers via emit_c. */
        mb_puts(&out,
                "/* cf_q* fixed-point helpers require micro prelude */\n");
    }

    RsModule mod;
    rs_module_init(&mod);
    rs_parse_module(source, &mod);
    rs_check_module(&mod);
    rs_borrow_check_module(&mod);
    rs_fold_module(&mod);
    rs_emit_c(&mod, &out);
    rs_module_free(&mod);

    cf_micro_diag_clear_source();
    cf_compile_pipeline(out.data);
    mb_free(&out);
}
