#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#include <setjmp.h>
#include "frontend/frontend.h"
#include "cfabric_ir.h"
#include "frontend/diag.h"
#include "policy.h"
#include "ts_value.h"
typedef char ts_aggregate_is_three_lines[sizeof(TsAggregate) == 192 ? 1 : -1];
#include "ts_number.h"

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>

static void ts_die(int line, const char *fmt, ...) __attribute__((noreturn));
/* Module variables get inferred types and may live in registers. A program can
 * still use one in a way the inference excluded: compile it again, with that
 * variable boxed, or with none inferred if the reason is not known. */
static jmp_buf ts_restart;
static bool ts_inferring;
static unsigned ts_restarts;
static uint32_t ts_data_end; /* of all globals this compilation gave an initial value */

/* AUDIT[ORANGE] TS-15 (source): ts_die longjmps to ts_restart during ts_inferring (double-compile errors) */
static void ts_die(int line, const char *fmt, ...) {
    if (ts_inferring) {
        ts_inferring = false;
        longjmp(ts_restart, 1);
    }
    va_list ap;
    va_start(ap, fmt);
    cf_micro_diag_v_error_at(line, 0, fmt, ap);
    va_end(ap);
}

/* Bound the work of constant folding. Reserve room for intermediate
 * products of repeated squaring, then copy only the normalized result. */
enum { TS_FOLD_WORDS = 256 };
static uint64_t fold_storage[TS_FOLD_WORDS * 4];
static size_t fold_used;

static CfTsBigInt *bi_new(size_t words) {
    size_t size = sizeof(CfTsBigInt) + words * sizeof(uint32_t);
    CfTsBigInt *b = (CfTsBigInt *)(fold_storage + fold_used);
    fold_used += (size + 7) / 8;
    if (fold_used > sizeof(fold_storage) / 8) ts_die(0, "BigInt folder overflow");
    memset(b, 0, size);
    b->box.tag = CF_TS_BIGINT;
    return b;
}

static void bi_drop(CfTsBigInt *b) { (void)b; }

typedef CfTsBigInt CfBigInt;
#include "../../runtime/bigint/bigint.h"

enum {
    TS_NAME = 256, TS_NUM, TS_STRING, TS_CONSOLE, TS_FUNCTION, TS_EXPORT, TS_LET, TS_CONST, TS_RETURN,
    TS_IF, TS_ELSE, TS_WHILE, TS_TRUE, TS_FALSE, TS_NULL, TS_UNDEFINED, TS_VOID,
    TS_IMPORT, TS_INTERFACE, TS_EXTENDS, TS_DEFAULT,
    TS_FOR, TS_BREAK, TS_CONTINUE, TS_INC, TS_DEC, TS_COMPOUND,
    TS_TYPEOF, TS_OPTIONAL, TS_NULLISH, TS_THROW, TS_NEW, TS_ENUM,
    TS_SWITCH, TS_CASE, TS_VAR, TS_CLASS, TS_THIS, TS_SUPER, TS_TRY, TS_CATCH, TS_FINALLY, TS_DO,
    TS_AWAIT, TS_YIELD, TS_DELETE, TS_INSTANCEOF, TS_IN, TS_ARROW, TS_SPREAD, TS_LOGICAL_ASSIGN,
    TS_TEMPLATE_HEAD, TS_TEMPLATE_MIDDLE, TS_TEMPLATE_END, TS_BIGINT,
    TS_EQ, TS_NE, TS_LOOSE_EQ, TS_LOOSE_NE, TS_LE, TS_GE, TS_AND, TS_OR, TS_UNSUPPORTED,
    TS_SHL, TS_SHR, TS_USHR, TS_POWER, TS_REGEXP,
};

/* Stay within the eight ARM64 argument registers for each type. macOS uses
 * compact stack slots for small C parameters once those registers fill up. */
enum { TS_MAX_PARAMS = 16 };
enum { TS_TYPE_STRING = TY_U16, TS_TYPE_ANY = TY_U64, TS_TYPE_BIGINT = TY_U32,
       TS_TYPE_PARTS = TY_I8, TS_TYPE_HANDLE = TY_U8, TS_TYPE_CONCAT = 255,
       TS_TYPE_NUM_RHS = 254, TS_TYPE_BIGINT_U64 = 253, TS_TYPE_INT = 252, TS_TYPE_SCALAR = 251 };

typedef struct {
    CfStr text;
    int kind;
    int line;
} TsToken;

typedef struct {
    TsToken token;
    const char *next;
    int next_line, previous_line;
    bool regexp_allowed;
    uint8_t template_count;
    uint16_t braces[16]; /* unmatched object/block braces per interpolation */
} TsLexer;

enum TsMemberKind { TS_METHOD, TS_GETTER, TS_SETTER, TS_EXPR_INIT, TS_STATIC_METHOD };

typedef struct {
    CfStr name;
    TsLexer body;
    enum TsMemberKind member_kind;
    uint32_t file;
    uint32_t first_default, class_id, static_owner, type_params;
    uint32_t receiver_class, next_variant, result_class;
    uint8_t required;
    uint16_t parameter_properties;
    bool expression_name, has_var;
    bool rest, async, generator, contains_await, has_closures, dynamic, arguments, borrow_params;
    uint64_t capture_names;
    uint64_t write_names;
    uint32_t original_params, original_names;
    uint8_t original_count;
    uint8_t param_elems[TS_MAX_PARAMS];
    uint32_t wrapper, mutable_slot;
    bool quiet; /* only compares its scalar parameters: runs no other code */
} TsFunction;

typedef struct {
    uint32_t first_method;
    size_t prefix_len;
    uint32_t method_count;
} TsModule;



typedef struct {
    uint32_t param_offset;
    uint8_t count, result;
} TsSignature;

typedef struct {
    uint8_t type;
    uint8_t elem_type; /* Known array element type, TY_VOID when unknown. */
    uint16_t wire;
    uint16_t dense_local; /* 1-based local index when dense_base/len are hoisted, else 0. */
    uint32_t class_id; /* Known instance type, zero for other boxed values. */
    bool nonneg; /* TS_TYPE_INT known to be at least zero */
    /* A value that may be a number has it in the slot `number` while the slot
     * `box` is null. The nodes from `first` to `read` make a box for those who
     * need one, see split_taken. */
    struct { uint32_t first; uint16_t read, number, box; } split;
} TsValue;

static TsValue ts_value(uint8_t type, uint16_t wire) {
    return (TsValue){.type = type, .wire = wire};
}

typedef struct {
    TsValue left, right;
    uint32_t count;
} TsConcat;

typedef struct {
    CfStr name;
    uint16_t slot;
    uint8_t type;
    uint8_t elem_type;
    bool read_only;
    uint32_t class_id;
    uint8_t scalar_count; /* contiguous number slots starting at slot */
    bool cell;
    bool borrowed;
    bool nonneg; /* integer loop variable that starts at zero or more and only grows */
    uint16_t dense_base_slot, dense_len_slot;
    uint8_t dense_kind_cached;
    bool optional; /* holds zero when there is nothing to release */
    uint16_t view_entries, view_length; /* slots, zero if the array has no view */
    bool dense_readonly;
    uint32_t global; /* 1-based module variable held by this entry local, else 0. */
    uint32_t const_bi_off; /* 1-based str_pool offset for const folded BigInt, else 0. */
} TsLocal;

/* Property accesses of an outermost loop keep what they saw last in slots,
 * which nodes set aside before the loop initialize. */
enum { TS_LOOP_SITES = 16 };

typedef struct {
    uint32_t next, end;
    uint16_t none;
    struct { uint16_t site, object, place; } known[TS_LOOP_SITES];
} TsLoopSites;

typedef struct TsControl {
    unsigned first_local;
    uint32_t step, end;
    struct TsControl *outer;
    bool is_switch, has_break;
    TsLoopSites sites; /* if there is no outer one */
} TsControl;

/* Values to release once a borrowed property or element was used: a slot is
 * zero if there is nothing to release. The last one owns the value itself. */
typedef struct {
    bool taken;
    uint8_t count, arrays;
    uint16_t owners[4], array[4];
} TsElement;

typedef struct {
    TsLexer lex;
    IPCore *core;
    /* The last property read, and the nodes releasing what it borrowed. */
    struct { TsElement element; uint32_t wire, first, end; } held;
    struct { uint32_t first, end; uint16_t text; int32_t literal; } same; /* the last test against a literal */
    uint16_t place_at; /* the slot with the address from find_place */
    struct { uint32_t first, read; uint16_t slot; } joined; /* the last number computed on two paths */
    unsigned seldom; /* inside code that rarely runs */
    struct { uint32_t call, end; } unknown; /* the last call that may change anything */
    uint32_t file;
    TsControl *control, *callback, *handler;
    struct TsHoists *hoists;
    TsLocal locals[MAX_LOCALS];
    CfStr scalar_keys[MAX_LOCALS];
    const TsLocal *scalar_this;
    const char *scalar_start;
    TsToken scalar_name;
    bool defines_properties;
    unsigned local_count, scope_start;
    struct TsFinally *cleanup;
    unsigned depth;
    bool syntax_only, has_handlers, needs_super, registering;
    bool generator_body;
    uint32_t resume_label, resume_index;
    bool async_body, saw_await, saw_closure, saw_receiver, saw_arguments, has_closures, in_closure;
    bool saw_write, saw_var;
    unsigned borrowed_params;
    uint64_t capture_names;
    uint64_t write_names;
    unsigned await_depth;
    uint32_t method_class; /* lexical owner used by super */
    uint32_t type_params, forward_count;
    uint32_t result_class; /* UINT32_MAX until the first return */
    uint32_t concat_count;
    unsigned u64_mod_depth;
    unsigned version_depth;
} TsParser;

/* Source slices, including parameter names, must survive both passes. */
enum { TS_MAX_FILES = 512, TS_IMPORT_BYTES = 4 * SRC_BUF_INITIAL_SIZE };
typedef struct {
    const char *path;
    bool loading, declaration, commonjs, wrapped, namespace_object;
    uint32_t exports_slot;
} TsFile;

typedef TsValue (*TsBuiltinCall)(TsParser *, uint32_t method, int line);

enum TsBindingKind {
    TS_TYPE, TS_HANDLE_TYPE, TS_FUNC, TS_NATIVE, TS_GLOBAL, TS_MUTABLE, TS_ENUM_OBJECT,
    TS_CLASS_DECL, TS_AMBIENT, TS_NAMESPACE, TS_FORWARD_NAMESPACE, TS_CJS_PARTIAL, TS_BUILTIN
};
typedef struct {
    CfStr name;
    uint32_t file, id;
    enum TsBindingKind kind;
    bool exported;
    TsBuiltinCall lower; /* TS_BUILTIN only. id selects the method. */
    bool deferred; /* A bare var can receive a static require or function. */
} TsBinding;

typedef struct {
    TsLexer lex;
    uint32_t file;
    int global; /* -1 for a statement */
    uint8_t type;
    bool is_enum, empty;
    uint32_t prototype_of; /* nonzero for shared class data */
    TsToken key;
    bool read_only;
    bool closures; /* source range contains an arrow or function expression */
    const char *end;
} TsInitializer;

static TsFile files[TS_MAX_FILES];
/* Function-only namespaces have lexical parents, no module initialization. */
static uint32_t namespace_parent[TS_MAX_FILES]; /* file index plus one */
static TsLexer namespace_body[TS_MAX_FILES];
static void activate_namespace(uint32_t file);
static char import_text[TS_IMPORT_BYTES];
static TsBinding bindings[MAX_CORES * 2];
/* An export alias neither creates a local name nor requires the declaration
 * to precede the export list. Resolve it once the file has been registered. */
typedef struct {
    uint32_t file;
    uint32_t source; /* file providing the binding, for export ... from */
    TsToken local, name;
    const TsBinding *binding;
    bool type_only;
} TsExport;
static TsExport exports[MAX_CORES * 2];
static uint32_t export_count;
static TsBinding namespace_exports[TS_MAX_FILES];
static uint32_t star_sources[MAX_CORES], star_count;
static TsInitializer initializers[MAX_CORES];
static uint32_t file_count, import_used, binding_count, initializer_count;
static bool uses_import_call;

/* Signatures and bodies are registered before lowering, so direct calls may
 * refer to functions declared later in the file. */
static TsFunction functions[MAX_CORES];
static uint32_t class_count, field_count;
static uint32_t global_classes[MAX_GLOBALS];
static uint8_t global_types[MAX_GLOBALS]; /* representation of the module variable */
/* Mentioned by a function; initialized already; lives in an entry local. */
static bool global_shared[MAX_GLOBALS], global_ready[MAX_GLOBALS], global_promoted[MAX_GLOBALS];
/* What earlier attempts at this compilation found out. */
static bool global_dynamic[MAX_GLOBALS], global_captured[MAX_GLOBALS];
/* Internal method parameters that receive dynamically keyed property values. */
static uint16_t boxed_string_params[MAX_CORES];
static bool rebox_methods;
static bool lowering_functions;
static TsToken global_const_str[MAX_GLOBALS];
typedef struct {
    TsToken token;
    uint8_t parameter; /* index among the preceding explicit parameters */
    uint32_t initializer; /* private expression core plus one, or zero */
} TsDefault;
static TsDefault defaults[MAX_CORES];
static uint32_t default_count;
static TsModule modules[MAX_CORES];
static uint16_t native_methods[MAX_EXTERNS];
static uint32_t module_count, method_count;
/* Concatenations stay in the frontend until their consumer is known. The
 * temporary array doubles as a traversal stack while flattening the tree. */
static TsConcat concats[MAX_NODES];
static TsValue concat_parts[MAX_NODES];

/* All fragments share the private parser state above. Registration records
 * declarations and dependencies before the second pass emits function bodies. */
static void syntax_members(TsParser *p);
static void syntax_type_parameters(TsParser *p);
static void syntax_block(TsParser *p);
static void syntax_parameters(TsParser *p);
static void syntax_end(TsParser *p);
static void syntax_statement(TsParser *p);
static bool syntax_expr(TsParser *p, int min_prec);
static TsValue expression(TsParser *p, int min_precedence);
static TsValue class_value(TsParser *p, uint32_t id);
static TsValue inline_closure(TsParser *p);
static TsValue make_inline_closure(TsParser *p, bool expression_name);
static int peek_kind(TsParser *p);
static void initialize_fields(TsParser *p, TsValue instance, uint32_t id);
static TsValue dynamic_constructor(TsParser *p, uint32_t id);
static TsValue materialize(TsParser *p, TsValue value);
static TsValue concatenate(TsParser *p, TsValue lhs, TsValue rhs, int line);
static TsValue throwing_builtin(TsParser *p, CfStr helper, uint8_t type, TsValue *args, uint8_t count);

static void record_reference(TsParser *p);
static TsValue require_value(TsParser *p);
static TsValue namespace_value(TsParser *p, uint32_t file);
#include "lexer.inc"
#include "bindings.inc"
#include "types.inc"
#include "values.inc"
static void begin_throwing_call(TsParser *p);
static void end_throwing_call(TsParser *p);
static uint32_t allocate_data(int line, uint8_t type, uint32_t size);
static void initial_word(uint32_t id, uint32_t offset, int64_t value);
#include "literals.inc"
#include "native.inc"
static bool arrow_head(TsLexer lex);
static void syntax_function(TsParser *p, bool optional_name);
static uint32_t allocate_global(int line);
#include "closures.inc"
#include "stdlib.inc"
static bool has_field(uint32_t id, CfStr name);
static bool is_collection_class(uint32_t id);
static int class_member(uint32_t class_id, CfStr name, enum TsMemberKind kind);
static int class_method(uint32_t class_id, CfStr name) {
    return class_member(class_id, name, TS_METHOD);
}
static int method_for_receiver(TsParser *p, int id, uint32_t receiver);
typedef struct {
    CfStr keys[TS_MAX_PARAMS];
    uint8_t source[TS_MAX_PARAMS]; /* constructor argument for each key, after this */
    uint8_t num_params;
} TsNumericLayout;
static unsigned numeric_layout(TsParser *p, uint32_t id, TsNumericLayout *layout);
static TsValue construct_instance(TsParser *p, TsToken local, uint8_t expected);
static TsValue scalar_member(TsParser *p, const TsLocal *local, uint8_t expected);
static TsValue base_constructor_call(TsParser *p, TsToken name, uint32_t base);
static bool js_class_file(const char *path);
static TsValue super_call(TsParser *p, TsToken token, bool statement);
static bool class_read_only(uint32_t class_id, CfStr key);
static TsValue sequence_expression(TsParser *p);
static bool is_update(TsToken token, int line, bool assign);
static TsValue update_property(TsParser *p, TsValue object, TsToken name, TsValue key, int prefix);
static TsValue update_local(TsParser *p, TsToken name, int prefix);
static void assign_local(TsParser *p, TsToken name, TsValue value);
static bool try_emit_ts_parallel_loop(TsParser *p, unsigned first);
#include "patterns.inc"
#include "promises.inc"
#include "calls.inc"
#include "expressions.inc"
#include "exceptions.inc"
#include "updates.inc"
#include "statements.inc"
#include "parallel.inc"
#include "callbacks.inc"
#include "closure_bodies.inc"
#include "modules.inc"
#include "declarations.inc"
#include "syntax.inc"

static void compile_program(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    cf_native_batches_reset();
    ts_reset_parallel();
    /* After a restart, initial values of the earlier pass must not end up
     * under other globals. */
    if (ts_data_end) memset(g_cf.data_arena, 0, ts_data_end);
    ts_data_end = 0;
    cf_reset_ir();
    dirent_class = emitter_class = capture_count = 0;
    memset(closures, 0, sizeof(closures));
    memset(functions, 0, sizeof(functions));
    memset(classes, 0, sizeof(classes));
    memset(files, 0, sizeof(files));
    memset(namespace_body, 0, sizeof(namespace_body));
    memset(g_cf.str_pool, 0, g_cf.str_used); /* a literal is padded with zeros */
    bool_boxes_ready = false;
    memset(regexp_offsets, 0, sizeof(regexp_offsets));
    fold_used = 0;
    g_cf.str_used = 0;
    field_count = class_count = module_count = method_count = default_count = type_param_count = 0;
    file_count = 1;
    memset(namespace_parent, 0, sizeof(namespace_parent));
    import_used = binding_count = export_count = star_count = initializer_count = file_order_count = 0;
    g_cf.diagnostic_file = path;
    cf_micro_diag_set_source("TypeScript", path, source);
    bool native = (g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64 ||
                   g_cf.target_arch == ARCH_RV64 || g_cf.target_arch == ARCH_RV32 ||
                   g_cf.target_arch == ARCH_WASM) &&
                  !(g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL));
    g_cf.console_only = cf_target_8086() || cf_target_cpm();
    bool freestanding = (cf_target_dos32() || g_cf.console_only) && (g_cf.cli_flags & CLI_BARE_METAL) &&
                 !(g_cf.cli_flags & (CLI_VERILOG | CLI_HOSTED));
    if (!native && !freestanding)
        ts_die(0, "expected WebAssembly, hosted ARM64, x86-64, RV64, RV32 "
                  "or the freestanding DOS or CP/M subset");

    static char canonical[PATH_MAX]; /* --size-report reads it after lowering */
    files[0].path = path && realpath(path, canonical) ? canonical : path;
    TsParser p = {.registering = true};
    nested_count = 0;
    uses_process = uses_import_call = false;
    register_file(&p, source, 0);
    load_nested_modules(&p);
    p.registering = false;
    prepare_js_functions();
    for (uint32_t i = 1; i <= class_count; i++)
        if (classes[i].prototype < 0) classes[i].prototype = (int)allocate_global(0);
    if (!g_cf.core_count && !initializer_count && !binding_count && !files[0].declaration)
        ts_die(1, "expected a declaration or console.log statement");
    int entry = files[0].wrapped ? -1 : find_function(0, CF_STR_LIT("main"));
    if (entry >= 0 && (functions[entry].file || functions[entry].async || functions[entry].generator)) entry = -1;
    int64_t parsed = cf_now_ns();
    uint32_t next = 0;
    lowering_functions = true;
    while (next < g_cf.core_count) {
        lower_function(&p, next++);
        cf_native_batch_save(MAX_NODES / 3);
    }
    if ((g_cf.cli_flags & CLI_SHARED) || entry >= 0 || initializer_count) {
        p.type_params = 0;
        if (g_cf.cli_flags & CLI_SHARED) lower_library(&p);
        else lower_entry(&p, entry);
        cf_native_batch_save(MAX_NODES / 3);
        while (next < g_cf.core_count) {
            uint32_t id = next++;
            if (g_cf.cores[id].is_defined) continue; /* entry or initializer group */
            lower_function(&p, id);
            cf_native_batch_save(MAX_NODES / 3);
        }
    }
    /* Collect every affected method before retrying instead of restarting
     * the module once per dynamic argument. */
    if (rebox_methods) longjmp(ts_restart, 1);
    for (uint32_t id = 0; id < g_cf.core_count; id++) g_cf.cores[id].is_defined = true;
    cf_native_batches_emit(start, parsed);
    g_cf.diagnostic_file = NULL;
}

void ts_compile_pipeline(const char *source, const char *path) {
    memset(global_dynamic, 0, sizeof(global_dynamic));
    memset(boxed_string_params, 0, sizeof(boxed_string_params));
    memset(global_captured, 0, sizeof(global_captured));
    ts_restarts = 0;
    ts_data_end = 0;
    ts_inferring = true;
    if (setjmp(ts_restart) && ++ts_restarts > 4) ts_inferring = false;
    rebox_methods = false;
    compile_program(source, path);
    ts_inferring = false;
}
