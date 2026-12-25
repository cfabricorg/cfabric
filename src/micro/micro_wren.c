/*
 * MicroWren (.wren) -> C99 frontend.
 *
 * This is the closed-world subset described in docs/micro-wren.md: classes,
 * getters, constructors, methods, scalar fields and Wren control flow, with
 * all member and type resolution done at compile time.  The generated C then
 * takes the ordinary CFabric pipeline, so the same source can run natively or
 * enter the HLS path when it stays inside the synthesizable scalar subset.
 */

#include "micro_common.h"
#include "policy.h"
#include "cfabric_ir.h"
#include "wren_internal.h"

#include "wren_lexer.inc"
#include "wren_parser.inc"
#include "wren_sema.inc"
#include "wren_codegen.inc"

void micro_wren_to_c(const char *src, MicroBuf *out) {
    WArena arena;
    memset(&arena, 0, sizeof(arena));
    WProgram *program = w_parse(src, &arena);
    w_analyze(program, &arena);
    w_emit_c(program, &arena, out);
    if (cf_safe_getenv("CF_WREN_DUMP_C")) fputs(out->data, stderr);
    w_arena_free(&arena);
}
