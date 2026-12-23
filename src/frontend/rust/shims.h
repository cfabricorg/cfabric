#ifndef CF_MICRO_RUST_SHIMS_H
#define CF_MICRO_RUST_SHIMS_H

#include <stdbool.h>
#include <stddef.h>

/* Explicit registry of Rust frontend compatibility shims.
 *
 * Every fallback used while accepting external crates is assigned an ID, a
 * root-cause category, a short justification, and the test that covers it.
 * Default builds preserve compatibility; CFABRIC_RS_STRICT_SHIMS=1 turns any
 * shim use into a compile error, and CFABRIC_RS_SHIM_TRACE=1 reports first use
 * with provenance so the inventory can be audited. */
typedef enum {
    RS_SHIM_NONE = 0,

    /* Syntax / preprocessing */
    RS_SHIM_PARSER_MACRO_RULES,
    RS_SHIM_PARSER_THREAD_LOCAL,
    RS_SHIM_PARSER_NESTED_FN_ALIAS,
    RS_SHIM_PARSER_UNKNOWN_MACRO_DROP,
    RS_SHIM_PARSER_LAYOUT_STYLE_PROPS,

    /* Synthetic core/std/futures types and associated items */
    RS_SHIM_PARSER_SYNTHETIC_PRELUDE,
    RS_SHIM_PARSER_STD_IO_RESULT,
    RS_SHIM_PARSER_STD_FMT_RESULT,
    RS_SHIM_PARSER_CORE_PRELUDE_PATHS,
    RS_SHIM_PARSER_CORE_ITERATOR_TYPES,
    RS_SHIM_PARSER_CORE_SIMD_TYPES,
    RS_SHIM_PARSER_ASSOC_PATH_PLACEHOLDER,
    RS_SHIM_CHECK_ORDERING_CONSTANTS,
    RS_SHIM_CHECK_PRIMITIVE_CONSTANTS,
    RS_SHIM_CHECK_FLOAT_CONSTANTS,
    RS_SHIM_CHECK_TRANSPARENT_WRAPPERS,
    RS_SHIM_CHECK_SHARED_POINTER,
    RS_SHIM_CHECK_CONTAINER_CONSTRUCTORS,
    RS_SHIM_CHECK_CONTAINER_METHODS,
    RS_SHIM_CHECK_BOX_ASSOCIATED,
    RS_SHIM_CHECK_PRIMITIVE_CONVERSIONS,
    RS_SHIM_CHECK_ARRAY_CONVERSIONS,
    RS_SHIM_CHECK_BUILTIN_TRAITS,
    RS_SHIM_CHECK_FUTURE_POLL_FN,
    RS_SHIM_CHECK_STD_IO_STREAM,
    RS_SHIM_CHECK_STD_ENV_VAR,
    RS_SHIM_CHECK_STD_PTR_NULL,
    RS_SHIM_CHECK_CORE_SIMD_INTRINSICS,
    RS_SHIM_CHECK_ANY_METHODS,
    RS_SHIM_CHECK_STD_DURATION,
    RS_SHIM_CHECK_THREAD_LOCAL_METHODS,

    /* Generic substitution / associated projection */
    RS_SHIM_PARSER_GENERIC_UNKNOWN,
    RS_SHIM_PARSER_ASSOC_TYPE_PLACEHOLDER,
    RS_SHIM_CHECK_PLACEHOLDER_TYPES,
    RS_SHIM_CHECK_LET_UNKNOWN,
    RS_SHIM_CHECK_ASSOCIATED_FN_FALLBACK,
    RS_SHIM_CHECK_LOCAL_CALLABLE,
    RS_SHIM_MONO_CLOSURE_CAPTURE_FALLBACK,

    /* Methods / projections */
    RS_SHIM_CHECK_PROJECTION_METHODS,
    RS_SHIM_CHECK_METHOD_FALLBACK,
    RS_SHIM_CHECK_ITERATOR_INDEX_ADAPTER,
    RS_SHIM_CHECK_ITERATOR_ADAPTER_PLACEHOLDER,
    RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER,
    RS_SHIM_LOWER_CONTAINER_SLICE,
    RS_SHIM_LOWER_CONTAINER_METHODS,
    RS_SHIM_LOWER_STD_DURATION,
    RS_SHIM_LOWER_THREAD_LOCAL_METHODS,

    /* Pattern binding / match semantics */
    RS_SHIM_PARSER_PATTERN_BARE_VARIANT,
    RS_SHIM_CHECK_PATTERN_BINDING_FALLBACK,
    RS_SHIM_CHECK_MATCH_EXHAUSTIVENESS_SKIP,
    RS_SHIM_CHECK_TUPLE_INDEX_FALLBACK,

    /* Place / mutability / indexing */
    RS_SHIM_CHECK_INDEX_PLACEHOLDER,
    RS_SHIM_CHECK_FIELD_ACCESS_FALLBACK,
    RS_SHIM_CHECK_LET_MUT_FROM_PROJ,
    RS_SHIM_BORROW_MATCH_ERGONOMICS,
    RS_SHIM_BORROW_TERMINATED_FLOW,

    RS_SHIM_COUNT
} RsShimId;

typedef enum {
    RS_SHIM_CAT_SYNTAX = 0,
    RS_SHIM_CAT_STD_TYPE,
    RS_SHIM_CAT_GENERIC_SUB,
    RS_SHIM_CAT_METHOD,
    RS_SHIM_CAT_PATTERN,
    RS_SHIM_CAT_MUTABILITY,
    RS_SHIM_CAT_LOWERING
} RsShimCategory;

typedef struct {
    RsShimId id;
    const char *key;
    RsShimCategory category;
    const char *reason;
    const char *test_id;
} RsShimInfo;

const RsShimInfo *rs_shim_info(RsShimId id);
const char *rs_shim_category_name(RsShimCategory category);
void rs_shim_use(RsShimId id, int line, int col);
void rs_shim_reset(void);

#define RS_SHIM(id, span) rs_shim_use((id), (span).line, (span).col)

#endif /* CF_MICRO_RUST_SHIMS_H */
