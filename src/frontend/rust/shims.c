#include "internal.h"
#include "diag.h"
#include <stdlib.h>
#include <string.h>

static const RsShimInfo k_shims[RS_SHIM_COUNT] = {
    [RS_SHIM_PARSER_MACRO_RULES] = {
        RS_SHIM_PARSER_MACRO_RULES, "parser.macro_rules", RS_SHIM_CAT_SYNTAX,
        "pre-expand macro_rules and generated helper macros before parsing",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_PARSER_THREAD_LOCAL] = {
        RS_SHIM_PARSER_THREAD_LOCAL, "parser.thread_local", RS_SHIM_CAT_SYNTAX,
        "lower thread_local! static storage to mutable local bindings",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_PARSER_NESTED_FN_ALIAS] = {
        RS_SHIM_PARSER_NESTED_FN_ALIAS, "parser.nested_fn_alias", RS_SHIM_CAT_SYNTAX,
        "bind nested fn declarations so calls resolve from the enclosing body",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_PARSER_UNKNOWN_MACRO_DROP] = {
        RS_SHIM_PARSER_UNKNOWN_MACRO_DROP, "parser.unknown_macro_drop", RS_SHIM_CAT_SYNTAX,
        "consume unsupported bang-macro invocations as empty/placeholder values",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_PARSER_LAYOUT_STYLE_PROPS] = {
        RS_SHIM_PARSER_LAYOUT_STYLE_PROPS, "parser.layout_style_props", RS_SHIM_CAT_SYNTAX,
        "expand #[with_layout_style_props] struct fields from iocraft-macros",
        "test_microrust.py::test_with_layout_style_props_fields"
    },
    [RS_SHIM_PARSER_SYNTHETIC_PRELUDE] = {
        RS_SHIM_PARSER_SYNTHETIC_PRELUDE, "parser.synthetic_prelude", RS_SHIM_CAT_STD_TYPE,
        "register synthetic core/std/futures prelude enums and wrapper structs",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_PARSER_STD_IO_RESULT] = {
        RS_SHIM_PARSER_STD_IO_RESULT, "parser.std_io_result", RS_SHIM_CAT_STD_TYPE,
        "model std::io::Result<T> with an opaque pointer-sized io::Error payload",
        "test_microrust.py::test_std_io_result_type_lowering"
    },
    [RS_SHIM_PARSER_STD_FMT_RESULT] = {
        RS_SHIM_PARSER_STD_FMT_RESULT, "parser.std_fmt_result", RS_SHIM_CAT_STD_TYPE,
        "model fmt::Result as Result<(), opaque error pointer>",
        "test_microrust.py::test_fmt_result_type_lowering"
    },
    [RS_SHIM_PARSER_CORE_PRELUDE_PATHS] = {
        RS_SHIM_PARSER_CORE_PRELUDE_PATHS, "parser.core_prelude_paths", RS_SHIM_CAT_STD_TYPE,
        "resolve core/std/alloc paths without full module/trait metadata",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_PARSER_CORE_ITERATOR_TYPES] = {
        RS_SHIM_PARSER_CORE_ITERATOR_TYPES, "parser.core_iterator_types", RS_SHIM_CAT_STD_TYPE,
        "model core/alloc iterator types with slice/enumerate runtime representations",
        "test_microrust.py::test_core_iterator_types_lowering"
    },
    [RS_SHIM_PARSER_CORE_SIMD_TYPES] = {
        RS_SHIM_PARSER_CORE_SIMD_TYPES, "parser.core_simd_types", RS_SHIM_CAT_STD_TYPE,
        "model core::arch SIMD vector types as fixed byte arrays for layout",
        "test_microrust.py::test_core_simd_types_lowering"
    },
    [RS_SHIM_PARSER_ASSOC_PATH_PLACEHOLDER] = {
        RS_SHIM_PARSER_ASSOC_PATH_PLACEHOLDER, "parser.assoc_path_placeholder", RS_SHIM_CAT_STD_TYPE,
        "treat unresolved builtin associated items/values as placeholders",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_ORDERING_CONSTANTS] = {
        RS_SHIM_CHECK_ORDERING_CONSTANTS, "check.ordering_constants", RS_SHIM_CAT_STD_TYPE,
        "fold std::sync::atomic::Ordering variants to integer constants",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_PRIMITIVE_CONSTANTS] = {
        RS_SHIM_CHECK_PRIMITIVE_CONSTANTS, "check.primitive_constants", RS_SHIM_CAT_STD_TYPE,
        "fold primitive MIN/MAX constants without full associated-const metadata",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_FLOAT_CONSTANTS] = {
        RS_SHIM_CHECK_FLOAT_CONSTANTS, "check.float_constants", RS_SHIM_CAT_STD_TYPE,
        "fold f32/f64 NAN/INFINITY/EPSILON associated constants",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_TRANSPARENT_WRAPPERS] = {
        RS_SHIM_CHECK_TRANSPARENT_WRAPPERS, "check.transparent_wrappers", RS_SHIM_CAT_STD_TYPE,
        "erase transparent wrapper constructors during checking",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_SHARED_POINTER] = {
        RS_SHIM_CHECK_SHARED_POINTER, "check.shared_pointer", RS_SHIM_CAT_STD_TYPE,
        "model Arc/Rc/Weak/Mutex/RefCell/Cell constructors and methods sparsely",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_CONTAINER_CONSTRUCTORS] = {
        RS_SHIM_CHECK_CONTAINER_CONSTRUCTORS, "check.container_constructors", RS_SHIM_CAT_STD_TYPE,
        "synthesize empty container struct literals for constructors/from_iter",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_CONTAINER_METHODS] = {
        RS_SHIM_CHECK_CONTAINER_METHODS, "check.container_methods", RS_SHIM_CAT_STD_TYPE,
        "derive container get/index pointers from generic template arguments",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_BOX_ASSOCIATED] = {
        RS_SHIM_CHECK_BOX_ASSOCIATED, "check.box_associated", RS_SHIM_CAT_STD_TYPE,
        "model Box::new/pin/from/into_raw/from_raw without heap lowering metadata",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_PRIMITIVE_CONVERSIONS] = {
        RS_SHIM_CHECK_PRIMITIVE_CONVERSIONS, "check.primitive_conversions", RS_SHIM_CAT_STD_TYPE,
        "model primitive from/try_from/from_*_bytes conversions",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_ARRAY_CONVERSIONS] = {
        RS_SHIM_CHECK_ARRAY_CONVERSIONS, "check.array_conversions", RS_SHIM_CAT_STD_TYPE,
        "model qualified array/slice/tuple try_from conversions as unresolved values",
        "test_microrust.py::test_qualified_array_try_from"
    },
    [RS_SHIM_CHECK_BUILTIN_TRAITS] = {
        RS_SHIM_CHECK_BUILTIN_TRAITS, "check.builtin_traits", RS_SHIM_CAT_STD_TYPE,
        "resolve known standard conversion/display trait calls as identities",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_FUTURE_POLL_FN] = {
        RS_SHIM_CHECK_FUTURE_POLL_FN, "check.future_poll_fn", RS_SHIM_CAT_STD_TYPE,
        "model core/std future::poll_fn eagerly by invoking its closure and awaiting the poll output",
        "test_microrust.py::test_future_poll_fn_eager"
    },
    [RS_SHIM_CHECK_STD_IO_STREAM] = {
        RS_SHIM_CHECK_STD_IO_STREAM, "check.std_io_stream", RS_SHIM_CAT_STD_TYPE,
        "model std::io stdout/stderr/stdin handles as opaque stream pointers",
        "test_microrust.py::test_std_io_stream_handles"
    },
    [RS_SHIM_CHECK_STD_ENV_VAR] = {
        RS_SHIM_CHECK_STD_ENV_VAR, "check.std_env_var", RS_SHIM_CAT_STD_TYPE,
        "model std::env::var as Result<String, opaque error pointer>",
        "test_microrust.py::test_std_env_var_result_lowering"
    },
    [RS_SHIM_CHECK_STD_PTR_NULL] = {
        RS_SHIM_CHECK_STD_PTR_NULL, "check.std_ptr_null", RS_SHIM_CAT_STD_TYPE,
        "model core::ptr null/null_mut/dangling as opaque null pointers",
        "test_microrust.py::test_std_ptr_null_lowering"
    },
    [RS_SHIM_CHECK_CORE_SIMD_INTRINSICS] = {
        RS_SHIM_CHECK_CORE_SIMD_INTRINSICS, "check.core_simd_intrinsics", RS_SHIM_CAT_STD_TYPE,
        "model core::arch aarch64 NEON intrinsics over fixed-byte vector structs",
        "test_microrust.py::test_core_simd_intrinsics_lowering"
    },
    [RS_SHIM_CHECK_ANY_METHODS] = {
        RS_SHIM_CHECK_ANY_METHODS, "check.any_methods", RS_SHIM_CAT_METHOD,
        "model core::any::Any type_id/downcast/is methods on dyn trait objects",
        "test_microrust.py::test_any_dyn_methods"
    },
    [RS_SHIM_CHECK_STD_DURATION] = {
        RS_SHIM_CHECK_STD_DURATION, "check.std_duration", RS_SHIM_CAT_STD_TYPE,
        "model std::time::Duration as synthetic secs/nanos struct with constructors and methods",
        "test_microrust.py::test_std_duration_lowering"
    },
    [RS_SHIM_CHECK_THREAD_LOCAL_METHODS] = {
        RS_SHIM_CHECK_THREAD_LOCAL_METHODS, "check.thread_local_methods", RS_SHIM_CAT_STD_TYPE,
        "model try_with/with on thread_local! lowered statics as Result/closure calls",
        "test_microrust.py::test_thread_local_methods"
    },
    [RS_SHIM_PARSER_GENERIC_UNKNOWN] = {
        RS_SHIM_PARSER_GENERIC_UNKNOWN, "parser.generic_unknown", RS_SHIM_CAT_GENERIC_SUB,
        "substitute unresolved generic type arguments/parameters with explicit unknown type",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_PARSER_ASSOC_TYPE_PLACEHOLDER] = {
        RS_SHIM_PARSER_ASSOC_TYPE_PLACEHOLDER, "parser.assoc_type_placeholder",
        RS_SHIM_CAT_GENERIC_SUB,
        "substitute unresolved concrete associated-type projections with an opaque i64 placeholder",
        "test_microrust.py::test_assoc_type_projection_lowering"
    },
    [RS_SHIM_CHECK_PLACEHOLDER_TYPES] = {
        RS_SHIM_CHECK_PLACEHOLDER_TYPES, "check.placeholder_unknown", RS_SHIM_CAT_GENERIC_SUB,
        "accept unknown/placeholder types in generic methods, fields and associated calls",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_LET_UNKNOWN] = {
        RS_SHIM_CHECK_LET_UNKNOWN, "check.let_unknown", RS_SHIM_CAT_GENERIC_SUB,
        "materialize unresolved let binding types as explicit unknown type",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_ASSOCIATED_FN_FALLBACK] = {
        RS_SHIM_CHECK_ASSOCIATED_FN_FALLBACK, "check.associated_fn_fallback", RS_SHIM_CAT_GENERIC_SUB,
        "fallback associated function/method lookup across generic instantiations",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_LOCAL_CALLABLE] = {
        RS_SHIM_CHECK_LOCAL_CALLABLE, "check.local_callable", RS_SHIM_CAT_GENERIC_SUB,
        "allow variable callees such as closure values as function-like calls",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_MONO_CLOSURE_CAPTURE_FALLBACK] = {
        RS_SHIM_MONO_CLOSURE_CAPTURE_FALLBACK, "mono.closure_capture_fallback", RS_SHIM_CAT_GENERIC_SUB,
        "complete missing closure capture parameters during monomorphization",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_PROJECTION_METHODS] = {
        RS_SHIM_CHECK_PROJECTION_METHODS, "check.projection_methods", RS_SHIM_CAT_METHOD,
        "treat as_ref/as_mut/get_mut/project and similar methods as identity proxies",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_METHOD_FALLBACK] = {
        RS_SHIM_CHECK_METHOD_FALLBACK, "check.method_fallback", RS_SHIM_CAT_METHOD,
        "accept unresolved method calls on approximated receivers as inferred",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_ITERATOR_INDEX_ADAPTER] = {
        RS_SHIM_CHECK_ITERATOR_INDEX_ADAPTER, "check.iterator_index_adapter", RS_SHIM_CAT_METHOD,
        "model slice iterator with_state_ids/with_pattern_ids adapters as explicit zero iterator frames",
        "test_microrust.py::test_iterator_index_adapter_placeholder"
    },
    [RS_SHIM_CHECK_ITERATOR_ADAPTER_PLACEHOLDER] = {
        RS_SHIM_CHECK_ITERATOR_ADAPTER_PLACEHOLDER, "check.iterator_adapter_placeholder", RS_SHIM_CAT_METHOD,
        "iterator adapter closure argument lowered to an unresolved placeholder; keep the base iterator",
        "test_microrust.py::test_iterator_adapter_placeholder_identity"
    },
    [RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER] = {
        RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, "lower.unknown_type", RS_SHIM_CAT_LOWERING,
        "surface unresolved/unknown types as explicit lowering errors",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_LOWER_CONTAINER_SLICE] = {
        RS_SHIM_LOWER_CONTAINER_SLICE, "lower.container_slice", RS_SHIM_CAT_LOWERING,
        "lower synthetic Vec/container as_slice as handle pointer with unknown length",
        "test_microrust.py::test_if_let_slice_pattern_from_vec_as_slice"
    },
    [RS_SHIM_LOWER_CONTAINER_METHODS] = {
        RS_SHIM_LOWER_CONTAINER_METHODS, "lower.container_methods", RS_SHIM_CAT_LOWERING,
        "lower synthetic Vec/container push/pop/len methods as stack placeholder results",
        "test_microrust.py::test_synthetic_container_lowering_placeholders"
    },
    [RS_SHIM_LOWER_STD_DURATION] = {
        RS_SHIM_LOWER_STD_DURATION, "lower.std_duration", RS_SHIM_CAT_LOWERING,
        "lower synthetic std::time::Duration secs/nanos constructors and methods",
        "test_microrust.py::test_std_duration_lowering"
    },
    [RS_SHIM_LOWER_THREAD_LOCAL_METHODS] = {
        RS_SHIM_LOWER_THREAD_LOCAL_METHODS, "lower.thread_local_methods", RS_SHIM_CAT_LOWERING,
        "lower thread_local! try_with/with closure invocations and Result wrapping",
        "test_microrust.py::test_thread_local_methods"
    },
    [RS_SHIM_PARSER_PATTERN_BARE_VARIANT] = {
        RS_SHIM_PARSER_PATTERN_BARE_VARIANT, "parser.pattern_bare_variant", RS_SHIM_CAT_PATTERN,
        "contextualize bare Some/Ok/Err/None patterns into Option/Result paths",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_PATTERN_BINDING_FALLBACK] = {
        RS_SHIM_CHECK_PATTERN_BINDING_FALLBACK, "check.pattern_binding_fallback", RS_SHIM_CAT_PATTERN,
        "bind nested constructor subpatterns even when subject type is approximated",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_MATCH_EXHAUSTIVENESS_SKIP] = {
        RS_SHIM_CHECK_MATCH_EXHAUSTIVENESS_SKIP, "check.match_exhaustiveness_skip", RS_SHIM_CAT_PATTERN,
        "skip enum exhaustiveness when pattern paths reference another approximated enum",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_TUPLE_INDEX_FALLBACK] = {
        RS_SHIM_CHECK_TUPLE_INDEX_FALLBACK, "check.tuple_index_fallback", RS_SHIM_CAT_PATTERN,
        "treat tuple indexing on approximated/non-tuple values as inferred",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_INDEX_PLACEHOLDER] = {
        RS_SHIM_CHECK_INDEX_PLACEHOLDER, "check.index_placeholder", RS_SHIM_CAT_MUTABILITY,
        "accept indexing on placeholder/container/Index-trait approximations as inferred",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_FIELD_ACCESS_FALLBACK] = {
        RS_SHIM_CHECK_FIELD_ACCESS_FALLBACK, "check.field_access_fallback", RS_SHIM_CAT_MUTABILITY,
        "treat field access on inferred/non-struct approximated values as inferred",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_CHECK_LET_MUT_FROM_PROJ] = {
        RS_SHIM_CHECK_LET_MUT_FROM_PROJ, "check.let_mut_from_projection", RS_SHIM_CAT_MUTABILITY,
        "mark locals bound from mutable projection methods as mutable places",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_BORROW_MATCH_ERGONOMICS] = {
        RS_SHIM_BORROW_MATCH_ERGONOMICS, "borrow.match_ergonomics", RS_SHIM_CAT_MUTABILITY,
        "propagate mutable-reference match ergonomics to pattern bindings",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
    [RS_SHIM_BORROW_TERMINATED_FLOW] = {
        RS_SHIM_BORROW_TERMINATED_FLOW, "borrow.terminated_flow", RS_SHIM_CAT_MUTABILITY,
        "treat return/break/continue arms as terminated for move/init joins",
        "test_microrust.py::test_rust_shim_registry_and_strict_mode"
    },
};

static int k_strict = -1;
static int k_trace = -1;
static bool k_used[RS_SHIM_COUNT];

static void init_modes(void) {
    if (k_strict >= 0) return;
    const char *s = getenv("CFABRIC_RS_STRICT_SHIMS");
    const char *t = getenv("CFABRIC_RS_SHIM_TRACE");
    k_strict = (s && s[0] && strcmp(s, "0") != 0) ? 1 : 0;
    k_trace = (t && t[0] && strcmp(t, "0") != 0) ? 1 : 0;
}

const RsShimInfo *rs_shim_info(RsShimId id) {
    if (id <= RS_SHIM_NONE || id >= RS_SHIM_COUNT) return NULL;
    return &k_shims[id];
}

const char *rs_shim_category_name(RsShimCategory category) {
    switch (category) {
    case RS_SHIM_CAT_SYNTAX: return "syntax";
    case RS_SHIM_CAT_STD_TYPE: return "std-type";
    case RS_SHIM_CAT_GENERIC_SUB: return "generic-substitution";
    case RS_SHIM_CAT_METHOD: return "method-resolution";
    case RS_SHIM_CAT_PATTERN: return "pattern-binding";
    case RS_SHIM_CAT_MUTABILITY: return "mutability-place";
    case RS_SHIM_CAT_LOWERING: return "lowering-placeholder";
    default: return "unknown";
    }
}

void rs_shim_reset(void) {
    memset(k_used, 0, sizeof(k_used));
    k_strict = -1;
    k_trace = -1;
}

void rs_shim_use(RsShimId id, int line, int col) {
    init_modes();
    const RsShimInfo *info = rs_shim_info(id);
    if (!info) return;
    bool first = !k_used[id];
    k_used[id] = true;
    if (first && k_trace) {
        fprintf(stderr,
                "cfabric: rust-shim %s [%s] %d:%d: %s (test %s)\n",
                info->key, rs_shim_category_name(info->category),
                line, col, info->reason, info->test_id);
    }
    if (k_strict) {
        cf_micro_diag_error_at(line, col,
                               "rust strict-shims: %s [%s]: %s",
                               info->key, rs_shim_category_name(info->category),
                               info->reason);
    }
}
