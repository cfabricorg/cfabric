#include "frontend/rust/internal.h"
#include "diag.h"

/* MicroRust (.rs) -> C99 translator delegating to the shared Jenga rs_
 * blocks in src/frontend/rust/. */
void micro_rust_to_c(const char *src, MicroBuf *out) {
    cf_micro_diag_set_source("microrust", NULL, src);

    RsModule mod;
    rs_module_init(&mod);
    rs_parse_module(src, &mod);
    rs_mono_module(&mod);
    rs_check_module(&mod);
    rs_borrow_check_module(&mod);
    rs_fold_module(&mod);
    rs_emit_c(&mod, out);
    rs_module_free(&mod);

    cf_micro_diag_clear_source();
}
