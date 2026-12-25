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
#include "policy.h"
#include "cfabric_ir.h"
#include "frontend/module_path.h"
#include "wren_internal.h"

#include "wren_lexer.inc"
#include "wren_parser.inc"
#include "wren_native_modules.inc"
#include "wren_native_sema.inc"
#include "wren_native_codegen.inc"
#include "wren_native_ir.inc"

bool micro_wren_native_try_direct_ir(const char *src, const char *path) {
    const char *en = cf_safe_getenv("CF_WREN_NATIVE_DIRECT_IR");
    if (en && strcmp(en, "0") == 0) return false;
    int64_t start_ns = cf_now_ns();
    w_native_diag = true;
    w_native_diag_path = path;
    WArena arena;
    memset(&arena, 0, sizeof(arena));
    WProgram *program = (WProgram *)w_alloc(&arena, sizeof(*program));
    wrn_load_modules(program, &arena, src, path);
    WrnInfo *info = wren_native_analyze(program, &arena);
    bool handled = wrn_try_emit_direct_ir(program, info, path, start_ns);
    w_arena_free(&arena);
    return handled;
}

void micro_wren_native_to_c(const char *src, const char *path, MicroBuf *out) {
    w_native_diag = true;
    w_native_diag_path = path;
    WArena arena;
    memset(&arena, 0, sizeof(arena));
    WProgram *program = (WProgram *)w_alloc(&arena, sizeof(*program));
    wrn_load_modules(program, &arena, src, path);
    WrnInfo *info = wren_native_analyze(program, &arena);
    wren_native_emit(program, info, &arena, out);
    if (cf_safe_getenv("CF_WREN_NATIVE_DUMP_C")) fputs(out->data, stderr);
    w_arena_free(&arena);
}
