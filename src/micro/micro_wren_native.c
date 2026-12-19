/*
 * Native dynamic Wren vertical slice (--lang=wren-native).
 *
 * A closed-world class/method program is lowered to C99 with boxed values, a
 * small runtime emitted into the same translation unit, and monomorphic
 * call-site caches.  It deliberately reuses the Wren lexer/parser from the
 * MicroWren frontend but has its own dynamic name binding and code generator:
 * numeric literals are doubles and instances are shared heap objects, matching
 * Wren rather than MicroWren's static value semantics.
 */

#define CF_WREN_NATIVE_ONLY 1
#include "micro_common.h"
#include "cfabric_ir.h"
#include "frontend/module_path.h"
#include "wren_internal.h"

#include "wren_lexer.inc"
#include "wren_parser.inc"
#include "wren_native_modules.inc"
#include "wren_native_sema.inc"
#include "wren_native_codegen.inc"

void micro_wren_native_to_c(const char *src, const char *path, MicroBuf *out) {
    w_native_diag = true;
    w_native_diag_path = path;
    WArena arena;
    memset(&arena, 0, sizeof(arena));
    WProgram *program = (WProgram *)w_alloc(&arena, sizeof(*program));
    wrn_load_modules(program, &arena, src, path);
    WrnInfo *info = wren_native_analyze(program, &arena);
    wren_native_emit(program, info, &arena, out);
    if (getenv("CF_WREN_NATIVE_DUMP_C")) fputs(out->data, stderr);
    w_arena_free(&arena);
}
