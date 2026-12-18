#include "rust/internal.h"
#include "diag.h"

/* MicroRust (.rs) -> C99 compiler (Jenga Tier 1).
 * Blocks live in src/micro/rust/:
 *   lex.c    - tokenizer with line/column spans
 *   ast.c    - AST arena + pretty-printer
 *   parse.c  - recursive-descent parser + HLS attributes
 *   emit_c.c - exact-width C99 emitter (Verilog HLS compatible)
 */
void micro_rust_to_c(const char *src, MicroBuf *out) {
    cf_micro_diag_set_source("microrust", NULL, src);

    RsModule mod;
    rs_module_init(&mod);
    rs_parse_module(src, &mod);
    rs_emit_c(&mod, out);
    rs_module_free(&mod);

    cf_micro_diag_clear_source();
}
