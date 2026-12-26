#include "frontend/frontend.h"
#include "frontend/assembly.h"
#include "policy.h"
#include "cfabric_ir.h"
#include "range_update.h"
#include "cf_vec.h"
#include "cbridge.h"
#include "lexer.h"
#include "module.h"
#include "pkgconfig/pkgconfig.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <float.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <termios.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach_time.h>
#endif

#if defined(__clang__)
#define V_HOST_CC "clang"
#elif defined(__GNUC__)
#define V_HOST_CC "gcc"
#else
#define V_HOST_CC "cc"
#endif

/* Strings are immutable, NUL-terminated literals. Arrays are borrowed
 * descriptors over immutable elements stored in the creating frame. */
enum {
    VT_VOID = TY_VOID, VT_INT = TY_I32, VT_BOOL = TY_BOOL, VT_STRING = TY_I8,
    VT_F32 = TY_F32, VT_F64 = TY_F64, VT_USIZE = TY_U64, VT_BYTE = TY_U8, VT_U32 = TY_U32,
    VT_I16 = TY_I16, VT_U16 = TY_U16, VT_I64 = TY_I64,
    VT_C_STRING = 16, VT_POINTER, VT_NIL, VT_ERROR, VT_I8, VT_NONE, VT_THREAD, VT_RUNE, VT_I32,
    VT_RECORD_BASE = 32, VT_ARRAY_VIEW = VT_RECORD_BASE + 1, VT_I128, VT_U128, VT_MESSAGE_ERROR,
    VT_ALIAS_BASE = VT_RECORD_BASE + 2048,
    VT_CHANNEL_BASE = 4096, VT_RESULT_BASE = 8192, VT_POINTER_BASE = 16384, VT_CALLBACK_BASE = 32768,
    VT_ARRAY_BASE = UINT16_MAX + 1, VT_THREAD_BASE = 1u << 30,
};
enum {
    V_MAX_TYPE_PARAMS = 8, V_MAX_TUPLE_ITEMS = 16, V_MAX_DEPTH = 128, V_MAX_SUM_VARIANTS = 32,
    V_MAX_RECORDS = VT_ALIAS_BASE - VT_RECORD_BASE, V_RECORD_BLOCK = 32,
    /* The public prefix follows builtin.array. CFabric ownership fields follow it. */
    V_ARRAY_OFFSET = 8, V_ARRAY_LENGTH = 16, V_ARRAY_CAPACITY = 24, V_ARRAY_FLAGS = 32,
    V_ARRAY_ELEMENT_SIZE = 40, V_ARRAY_DESCRIPTOR_SIZE = 48,
    V_ARRAY_FIELD_OWNER = V_ARRAY_DESCRIPTOR_SIZE, V_ARRAY_FIELD_WRITER = 56,
    V_ARRAY_SLICE_MARKER = 64, V_ARRAY_HAS_SLICES = 72, V_ARRAY_EXTERNAL_DATA = 73,
    V_ARRAY_DATA_OWNER = 80, V_ARRAY_HEADER = 88,
    V_ARRAY_NOSLICES = 1 << 0, V_ARRAY_NOGROW = 1 << 2, V_ARRAY_NOFREE = 1 << 3,
    V_ARRAY_MANAGED = 1 << 4, V_ARRAY_NOSCAN_DATA = 1 << 5, V_ARRAY_IS_SLICE = 1 << 6,
    V_C_NAMESPACE = V_MAX_MODULES + 1,
    V_STRING_MEMBER = UINT16_MAX,
};
typedef uint32_t VType;
typedef enum { V_ASSIGN_STATEMENT, V_FOR_INIT, V_FOR_POST } VAssignment;

typedef struct {
    CfStr names[V_MAX_TYPE_PARAMS];
    VLexer constraints[V_MAX_TYPE_PARAMS];
    uint8_t count;
} VTypeParams;

typedef struct {
    VTypeParams params;
    VType types[V_MAX_TYPE_PARAMS];
} VTypeBindings;

typedef struct {
    const CfStr *names;
    const VType *types;
    unsigned count;
} VInferenceNames;

typedef struct {
    VType type;
    uint16_t wire, string_binding, shared_address;
    uint16_t closure_function; /* Capturing literal function index plus one. */
    uint16_t interface_box; /* Source header for str() on an extracted record, plus one. */
    uint16_t string_size; /* Byte-count wire plus one, or zero when absent. */
    uint16_t string_address; /* Address of a string binding, plus one. */
    uint16_t iteration_address; /* Address of a mutable iteration element, plus one. */
    uint16_t enum_slot, scalar_address; /* Writable enum slot or scalar address wire, plus one. */
    uint16_t array_binding; /* Wire to a writable array header, plus one. */
    uint16_t option_address; /* Original option storage before a read, plus one. */
    uint16_t payload_address; /* Mutable payload selected by an option guard, plus one. */
    uint16_t snapshot_data; /* Data pointer saved when copying an array header, plus one. */
    uint16_t array_slot, element_owner; /* Indexed array's slot and allocation owner, plus one. */
    uint16_t buffer_storage; /* Optional wire to the allocating frame's buffer metadata, plus one. */
    uint16_t buffer_capacity; /* Remaining capacity of a byte array address, plus one. */
    uint32_t narrow_if_true, narrow_if_false;
    CfStr numeric_spelling;
    uint8_t sum_arms;
    bool shared, writable, terminates, shared_owner, borrowed_array, addressable_record, stable_record, reference_result;
    bool record_reference; /* A mut parameter or reference receiver passed by address. */
    bool iteration_ref; /* A mutable for-in binding backed by the collection. */
    bool failure, numeric_literal, global_record, borrowed_option, reflected_option, reflected_enum, mutable_reference;
    bool single_c_byte, boxed_argument, fresh_array, slice_view, fixed_slice, sort_reference, untyped_float, untyped_integer, pointer_identity, local_method;
} VValue;

typedef struct {
    CfStr name;
    int previous;
    unsigned block_depth;
    VType type;
    uint32_t string_offset, scalar_offset, literal_path, constant_index, projection;
    CfStr numeric_spelling;
    uint16_t buffer_slot, string_size, scalar_address_slot, element_owner, aggregate_slot;
    uint16_t range_start, range_end; /* Constant bound wires plus one for immutable range counters. */
    bool volatile_cell, implicit, initializer_index, shared, mutable, element_ref, iteration_ref, borrowed_array, array_binding, addressable_record;
    bool mutable_parameter, array_parameter, stable_record, element_borrow, borrowed_record, sort_reference, reference_parameter, local_method;
} VLocal;

typedef struct {
    const char *comparison;
    int a, b;
    unsigned side, operands[2];
} VSortOrder;

typedef struct VLoop {
    struct VLoop *outer;
    CfStr name;
    uint32_t step, end;
    unsigned defer_base;
    bool has_break;
} VLoop;

typedef struct {
    VLexer body;
    int locals;
    bool unsafe;
    uint16_t unlock, locked_local, skip_unlock;
    uint32_t locked_field;
} VDefer;

typedef struct {
    VToken name;
    uint32_t label;
    bool defined;
} VLabel;

typedef struct VComptimeField VComptimeField;
typedef struct VComptimeFrame VComptimeFrame;

typedef struct {
    VLexer lex;
    const char *html_source;
    IPCore *core;
    VProgram *program;
    CfPkgConfig *packages;
    uint16_t file, bindings;
    bool bridge_context;
    VLocal locals[MAX_LOCALS];
    const VInferenceNames *inference_names;
    int local;
    VType local_record;
    uint16_t reuse_slot, reuse_end;
    uint64_t retained_slots[PNR_WORDS];
    VLoop *loop;
    VSortOrder *sort_order;
    const VComptimeField *comptime_field;
    VComptimeFrame *comptime_frame;
    VDefer defers[V_MAX_DEPTH];
    VDefer function_defers[V_MAX_DEPTH], root_defers[V_MAX_DEPTH];
    VLabel labels[MAX_LOCALS];
    unsigned defer_count, function_defer_count, root_defer_count, label_count, depth, block_depth, guard_depth;
    unsigned pointer_argument_depth, discard_expression_depth, expected_branch_depth, match_subject_depth;
    unsigned result_return_depth, display_depth;
    const char *assignment_selector;
    uint32_t narrowing;
    uint32_t return_label, return_targets[V_MAX_DEPTH];
    struct { uint32_t message, target; } panic_blocks[64];
    unsigned panic_count;
    bool share_panics;
    uint32_t exit_label;
    unsigned return_count;
    uint16_t function_defer_base, return_slot, resume_slot;
    uint16_t exit_slot, array_owner_slot;
    VType exit_type;
    VValue array_scope;
    int startup_core, exit_core, failure_core, interface_equal_core;
    int string_alloc_core, literal_size_core;
    uint32_t arguments_offset, allocations_offset, strings_offset, exit_callbacks_offset;
    uint32_t workers_offset, sentinel_offset, none_error_offset;
    VType result_type, expected_enum, expected_integer, expected_record_reference, expected_branch, initializing_enum;
    bool in_defer, in_constant, in_if_condition, unsafe, tests, declaring_records, direct_array_access, noreturn;
    bool scanning_static, saving_static, array_scope_used, load_builtin_declarations, short_record_argument;
    unsigned constant_map_value_depth;
    bool resolving_constant_map;
    uint32_t constant_array_index; /* One-based, zero outside a fixed array initializer. */
    bool constant_index_used;
} VParser;

typedef struct {
    uint16_t slot, buffer_slot, string_size_slot;
    VType type, expected, fallback_payload, arm_enum;
    uint8_t sum_arms;
    uint32_t offset, pending_enum, none_label;
    bool writable_array, has_string_size, discard, returns_result, infer_branch_integer;
} VJoin;

typedef struct {
    VToken member;
    uint32_t previous;
    uint16_t wire;
} VPendingEnum;

typedef struct {
    CfStr message, deadline;
    bool present;
} VDeprecation;

typedef struct {
    uint64_t words[CF_PARAM_WORDS];
} VParameterMask;

static void set_parameter_bit(VParameterMask *mask, unsigned index) {
    mask->words[index / 64] |= UINT64_C(1) << (index % 64);
}

static bool parameter_bit(VParameterMask mask, unsigned index) {
    return (mask.words[index / 64] & (UINT64_C(1) << (index % 64))) != 0;
}

static bool same_parameter_mask(VParameterMask a, VParameterMask b) {
    return !memcmp(a.words, b.words, sizeof(a.words));
}

static bool has_mutable_parameters(VParameterMask mask) {
    return !same_parameter_mask(mask, (VParameterMask){0});
}

typedef struct {
    uint32_t start, count;
} VMemberAttributes;

typedef struct {
    CfStr name, owner;
    VMemberAttributes attributes;
    VLexer body;
    const char *expression_end;
    uint16_t file, generic, bindings;
    uint32_t name_line, name_column;
    uint32_t capture_start, capture_size, capture_alignment;
    uint16_t capture_count;
    const VComptimeField *comptime_captures;
    VType result, receiver, params[MAX_CALL_ARGS];
    VParameterMask mutable_params, reference_params, shared_params;
    uint8_t param_count;
    uint16_t string_abi_variant;
    bool sized_params;
    uint32_t mutable_visit;
    bool public, direct_array_access, unsafe_call, releases_receiver, inactive, borrow_receiver, noreturn, variadic, markused;
    VDeprecation deprecated;
} VFunction;

typedef struct {
    VType result, params[MAX_CALL_ARGS];
    VParameterMask mutable_params;
    uint16_t c_signature, adapter;
    uint8_t count;
    bool variadic;
} VCallback;

typedef struct {
    VType payload;
    char name[CF_IDENT_SIZE + 1];
} VResultType;

typedef struct {
    VType element;
    char name[CF_IDENT_SIZE];
} VChannelType;

typedef struct {
    char name[CF_IDENT_SIZE + 4];
    VType target, pointee;
    uint8_t depth;
    bool c_typedef;
} VPointerType;

typedef struct {
    CfStr name;
    CfStr c_name; /* @[c: 'symbol'] rename; empty means bind to name itself */
    uint16_t id, header_file;
    VType result;
    uint32_t param_offset;
    int line;
    uint8_t count;
    VParameterMask mutable_params;
    bool variadic, c_extern, constant, address, noreturn;
} VForeign;

typedef union {
    __uint128_t wide;
    int64_t integer;
    double real;
    uint32_t string, function;
} VScalar;

typedef struct {
    CfStr name;
    uint32_t offset, default_expression;
    VMemberAttributes attributes;
    VType type;
    bool shared, public, mutable, embedded, inline_array, array_binding, required, borrowed_record, reference_parameter;
    bool volatile_cell, has_default, reference, unsafe_call, interface_field, sized_string, reflected_write, captured_cell;
    bool packed_int; /* C fields and internal 32-bit metadata exposed as V int. */
    VScalar initial;
} VField;

typedef struct {
    CfStr name;
    VToken argument, quoted;
    uint16_t module;
    uint32_t literal_plus_one;
} VFieldAttribute;

typedef struct {
    char name[CF_IDENT_SIZE];
    VLexer body;
    VMemberAttributes attributes;
    const char *anonymous_source;
    VField *fields;
    CF_VEC(VType) parents;
    size_t field_capacity;
    uint32_t size, alignment, field_count, union_default, requested_size;
    VType type, previous_local;
    uint16_t module, file, generic, bindings;
    uint8_t pack;
    bool public, has_array, params, noinit, heap, laid_out, laying_out, explicit_layout;
    bool is_union, is_sum, is_option, is_interface, is_map, is_tuple, opaque_c, local;
} VRecord;

typedef struct {
    CfStr name;
    VTypeParams type_params;
    VLexer body;
    VMemberAttributes attributes;
    uint32_t alignment;
    uint16_t module, file;
    uint8_t pack;
    bool public, params, noinit, heap, is_sum, is_interface, is_alias, direct_variant;
} VGenericRecord;

typedef struct {
    VType element;
    uint32_t length;
    char *name;
} VArrayType;

typedef struct {
    char name[CF_IDENT_SIZE];
    VLexer target;
    VType base, aliased, enum_base;
    uint16_t module, file, generic, bindings;
    size_t enum_first, enum_count, enum_values;
    VMemberAttributes attributes;
    bool public, resolving, flag_enum, allow_multiple;
} VNamedType;

typedef struct {
    CfStr name;
    int64_t value;
    VMemberAttributes attributes;
    VLexer initializer;
    int line;
    bool pending, resolving;
} VEnumMember;

typedef struct {
    VType type;
    bool untyped_float, untyped_integer, integer_literal, repeated, runtime;
    VScalar value;
    uint32_t first, count;
} VStaticValue;

typedef struct {
    CfStr name;
    VScalar value;
    VToken initializer, reference;
    VLexer expression, static_initializer;
    CfStr qualifier;
    VType type;
    uint16_t module, file, initializer_id, getter;
    uint32_t value_offset, state_offset;
    uint32_t array_first, array_count, static_storage_plus_one, array_header_plus_one;
    size_t aliased_constant;
    bool public, process_arguments, resolving, markused, untyped_float, untyped_integer, array_repeated;
} VConstant;

typedef struct {
    CfStr name;
    VToken initializer, c_type, c_initializer;
    VLexer expression;
    VStaticValue initial;
    VType type;
    uint16_t module, file, initializer_id, c_address;
    uint32_t offset;
    int line;
    bool initialize_default;
    bool volatile_cell; /* `volatile` prefix parsed; load/store threading pending. */
    bool c_extern;      /* @[c_extern] __global C.name Type: data lives outside. */
} VGlobal;

typedef struct {
    VLexer expression;
    uint16_t function;
} VFieldDefault;

static void *v_reserve(void *old, size_t *capacity, size_t count, size_t size, int at, const char *message) {
    void *data = cf_vec_reserve(old, capacity, count, size);
    if (!data) cf_die(at, "%s", message);
    return data;
}

#define V_RESERVE(vec, n, at, msg) \
    ((vec).data = v_reserve((vec).data, &(vec).capacity, n, sizeof(*(vec).data), at, msg))

static VProgram program;
static VFunction functions[MAX_CORES];
/* IDs plus one. Replacing a platform override retains its original slot. */
static uint16_t function_heads[MAX_CORES], function_next[MAX_CORES];
static VForeign foreign_functions[MAX_EXTERNS];
static CF_VEC(VType) foreign_params;
typedef CF_VEC(VType) VDynamicTags;
static VDynamicTags interface_tags, error_tags;
static unsigned foreign_count;
/* Layout can register more types while retaining pointers to earlier records. */
static VRecord *record_blocks[V_MAX_RECORDS / V_RECORD_BLOCK];
static unsigned record_count;
static CF_VEC(VFieldDefault) field_defaults;
static CF_VEC(bool) initialized_fields;
typedef struct {
    uint32_t offset, size;
    VType type;
} VLiteralField;
static CF_VEC(VLiteralField) literal_fields;
static CF_VEC(VGenericRecord) generic_records;
typedef struct {
    CfStr name;
    bool field, explicit_address, direct, member_address, mutable_capture, escapes_binding;
} VAddressedName;

static CF_VEC(VAddressedName) addressed_names;
static CF_VEC(CfStr) escaping_arrays;
static CF_VEC(VTypeBindings) type_bindings;
static CF_VEC(VArrayType) arrays;
static CF_VEC(VNamedType) named_types;
static CF_VEC(VFieldAttribute) field_attributes;
static CF_VEC(VField) closure_captures;
typedef struct {
    const char *site;
    const VField *field;
    uint32_t core, offset;
} VStaticLocal;
static CF_VEC(VStaticLocal) static_locals;
static CF_VEC(VEnumMember) enum_members;
static CF_VEC(VPendingEnum) pending_enums;
static VType array_flags_type, channel_state_type;
static CF_VEC(uint64_t) enum_cases;
static CF_VEC(VConstant) constants;
typedef struct { uint32_t offset, length; } VBinaryLiteral;
static CF_VEC(VBinaryLiteral) binary_literals;
static CF_VEC(VStaticValue) array_constants;
static CF_VEC(VStaticValue) static_array_items;
static CF_VEC(VValue) array_items;
static CF_VEC(VGlobal) globals;
/* Literal initializers of globals, collected in the declaring pass so
 * static folds resolve them regardless of pass-2 registration order. */
typedef struct { uint16_t module; CfStr name; VStaticValue initial; } VLiteralGlobal;
static CF_VEC(VLiteralGlobal) literal_globals;
static CF_VEC(VCallback) callbacks;
static CF_VEC(VResultType) results, threads;
static CF_VEC(VChannelType) channels;
static CF_VEC(VPointerType) pointer_types;
static uint32_t empty_array_offset, empty_string_offset;
static const char *output_path;
static bool cli_input, cli_object, cli_worker;
static CF_VEC(char *) link_artifacts;
static size_t link_object_count;
static CF_VEC(char *) source_cflags;
typedef struct {
    CfStr name;
    VLexer body;
    VType type;
    uint16_t file;
    bool c_typedef, resolving;
} VCRecordDeclaration;
static CF_VEC(VCRecordDeclaration) c_records;
typedef struct {
    CfStr name;
    uint16_t module;
    VStaticValue value;
} VCIntegerConstant;
static CF_VEC(VCIntegerConstant) c_integer_constants;

void v_set_output_path(const char *path, bool object, bool worker) {
    output_path = path;
    cli_input = true;
    cli_object = object;
    cli_worker = worker;
}

char *const *v_link_artifacts(size_t *count) {
    *count = link_artifacts.count;
    return link_artifacts.data;
}

char *const *v_source_cflags(size_t *count) {
    *count = source_cflags.count;
    return source_cflags.data;
}

static uint16_t current_module(const VParser *p) { return p->program->files[p->file].module; }
static bool vlib_string_receiver(VType receiver, uint16_t module) {
    return receiver == VT_STRING && module == V_BUILTIN_NAMESPACE;
}

static bool alias_type(VType type) { return type >= VT_ALIAS_BASE && type < VT_CHANNEL_BASE; }
static const VNamedType *alias_of(VType type) { return &named_types.data[type - VT_ALIAS_BASE]; }
static VType enum_identity(VType type) {
    if (!alias_type(type)) return VT_VOID;
    const VNamedType *named = alias_of(type);
    return named->enum_count ? type : named->enum_base;
}
static bool enum_type(VType type) { return enum_identity(type) != VT_VOID; }
static const VNamedType *enum_definition(VType type) {
    VType identity = enum_identity(type);
    return identity ? alias_of(identity) : NULL;
}
static bool flag_enum_type(VType type) {
    const VNamedType *definition = enum_definition(type);
    return definition && definition->flag_enum;
}
static VType underlying(VType type) { return alias_type(type) ? alias_of(type)->base : type; }
/* The scalar IR holds one machine word. Keep both halves of a 128-bit
 * integer together using the same indirect storage as a record. */
static bool int128_type(VType type) {
    type = underlying(type);
    return type == VT_I128 || type == VT_U128;
}
static bool record_type(VType type) {
    type = underlying(type);
    return type >= VT_RECORD_BASE && type < VT_ALIAS_BASE;
}
static VRecord *record_of(VType type) {
    unsigned index = underlying(type) - VT_RECORD_BASE;
    return &record_blocks[index / V_RECORD_BLOCK][index % V_RECORD_BLOCK];
}
static VRecord *add_record(int at) {
    if (record_count == V_MAX_RECORDS) cf_die(at, "V: too many concrete record types");
    unsigned block = record_count / V_RECORD_BLOCK;
    if (!record_blocks[block]) {
        record_blocks[block] = malloc(V_RECORD_BLOCK * sizeof(VRecord));
        if (!record_blocks[block]) cf_die(at, "V: cannot allocate record types");
    }
    VType type = VT_RECORD_BASE + record_count++;
    VRecord *record = record_of(type);
    *record = (VRecord){.type = type};
    return record;
}

static VField *add_field(VRecord *record, VField field, int at) {
    if (record->field_count == INT_MAX) cf_die(at, "V: too many fields in '%s'", record->name);
    VField *data = cf_vec_reserve(record->fields, &record->field_capacity,
                                  (size_t)record->field_count + 1, sizeof(*data));
    if (!data) cf_die(at, "V: cannot allocate fields for '%s'", record->name);
    record->fields = data;
    data[record->field_count] = field;
    return &data[record->field_count++];
}

/* Nested literals may grow this buffer. Keep offsets into it while parsing. */
static size_t begin_field_set(const VRecord *record, int at) {
    size_t base = initialized_fields.count;
    if (!record->field_count) return base;
    size_t end = base + record->field_count;
    bool *data = V_RESERVE(initialized_fields, end, at, "V: cannot track initialized fields");
    initialized_fields.count = end;
    memset(data + base, 0, (end - base) * sizeof(*data));
    return base;
}

static void mark_field_initialized(const VRecord *record, size_t position, int at) {
    if (initialized_fields.data[position]) cf_die(at, "V: duplicate field in '%s' literal", record->name);
    initialized_fields.data[position] = true;
}
static bool option_type(VType type) { return record_type(type) && record_of(type)->is_option; }
static bool void_option(VType type) { return option_type(type) && record_of(type)->fields[0].type == VT_VOID; }
static bool interface_type(VType type) { return record_type(type) && record_of(type)->is_interface; }
static bool map_type(VType type) { return record_type(type) && record_of(type)->is_map; }
static bool tuple_type(VType type) { return record_type(type) && record_of(type)->is_tuple; }
static bool sum_type(VType type) {
    return record_type(type) && record_of(type)->is_sum && !record_of(type)->is_option;
}
static bool variant_destination(VType type) {
    return record_type(type) && (record_of(type)->is_sum || record_of(type)->is_interface);
}
static bool embeds_error(VType type) {
    if (!record_type(type)) return false;
    const VRecord *record = record_of(type);
    if (underlying(type) == VT_RECORD_BASE) return true;
    for (uint32_t i = 0; i < record->field_count; i++)
        if (record->fields[i].embedded && embeds_error(record->fields[i].type)) return true;
    return false;
}

static bool array_type(VType type) {
    type = underlying(type);
    return type >= VT_ARRAY_BASE && type < VT_THREAD_BASE;
}
static bool thread_type(VType type) {
    type = underlying(type);
    return type == VT_THREAD || (type >= VT_THREAD_BASE && type - VT_THREAD_BASE < threads.count);
}
static VType thread_result(VType type) {
    type = underlying(type);
    return type == VT_THREAD ? VT_VOID : threads.data[type - VT_THREAD_BASE].payload;
}
static bool channel_type(VType type) {
    type = underlying(type);
    return type >= VT_CHANNEL_BASE && type < VT_RESULT_BASE;
}
static const VChannelType *channel_of(VType type) { return &channels.data[underlying(type) - VT_CHANNEL_BASE]; }
/* Layout can intern more array types while using an existing descriptor. */
static VArrayType array_of(VType type) { return arrays.data[underlying(type) - VT_ARRAY_BASE]; }
static bool pointer_type(VType type) {
    type = underlying(type);
    return type >= VT_POINTER_BASE && type < VT_CALLBACK_BASE;
}
static VType single_pointer_target(VType type) {
    if (!pointer_type(type)) return VT_VOID;
    const VPointerType *pointer = &pointer_types.data[underlying(type) - VT_POINTER_BASE];
    return pointer->depth == 1 ? pointer->target : VT_VOID;
}

static bool byte_pointer(VType type) {
    return underlying(single_pointer_target(type)) == VT_BYTE;
}
static bool byte_buffer_pointer(VType type) {
    return underlying(type) == VT_POINTER || byte_pointer(type);
}
static VType array_pointer_target(VType type) {
    VType target = single_pointer_target(type);
    return array_type(target) ? target : VT_VOID;
}
static VType map_pointer_target(VType type) {
    VType target = single_pointer_target(type);
    return map_type(target) ? target : VT_VOID;
}

static bool string_reference(VType type) {
    return underlying(single_pointer_target(type)) == VT_STRING;
}
static bool callback_type(VType type) {
    type = underlying(type);
    return type >= VT_CALLBACK_BASE && type < VT_ARRAY_BASE;
}
static const VCallback *callback_of(VType type) { return &callbacks.data[underlying(type) - VT_CALLBACK_BASE]; }
static bool result_type(VType type) { return type >= VT_RESULT_BASE && type < VT_POINTER_BASE; }
static VType result_payload_type(VType type) { return results.data[type - VT_RESULT_BASE].payload; }
static bool indirect_result(VType type) { return record_type(type) || result_type(type); }
static bool borrows_array(VType type) {
    return array_type(type) || (record_type(type) && record_of(type)->has_array);
}
static VType returned_array_target(VType type) {
    VType target = array_pointer_target(result_type(type) ? result_payload_type(type) : type);
    return target && !array_of(target).length ? target : VT_VOID;
}

static bool owns_array_result(VType type) {
    return borrows_array(result_type(type) ? result_payload_type(type) : type);
}

static bool uses_mutable_cell(VType type) {
    return !record_type(type) && !array_type(type);
}

static uint8_t native_parameter_count(VType result, uint8_t count, int at) {
    unsigned total = count + indirect_result(result) + owns_array_result(result);
    if (total > MAX_CALL_ARGS) cf_die(at, "V: too many parameters with implicit return storage");
    return (uint8_t)total;
}

static VRecord *find_record(uint16_t module, CfStr name) {
    for (VType type = VT_RECORD_BASE; type < VT_RECORD_BASE + record_count; type++) {
        VRecord *record = record_of(type);
        if (!record->local && !record->generic && record->module == module && cf_str_eq(cf_str_cstr(record->name), name))
            return record;
    }
    return NULL;
}

static int find_generic_record(uint16_t module, CfStr name) {
    for (size_t i = 0; i < generic_records.count; i++) {
        const VGenericRecord *record = &generic_records.data[i];
        if (record->module == module && cf_str_eq(record->name, name)) return (int)i;
    }
    return -1;
}

static VType bound_type(const VParser *p, CfStr name) {
    if (!p->bindings) return VT_VOID;
    const VTypeBindings *bindings = &type_bindings.data[p->bindings - 1];
    for (uint8_t i = 0; i < bindings->params.count; i++)
        if (cf_str_eq(name, bindings->params.names[i])) return bindings->types[i];
    return VT_VOID;
}

static uint16_t save_type_bindings(const VTypeBindings *bindings, int at) {
    if (type_bindings.count == UINT16_MAX) cf_die(at, "V: too many generic instances");
    VTypeBindings *data = V_RESERVE(type_bindings, type_bindings.count + 1, at, "V: cannot allocate generic type arguments");
    data[type_bindings.count++] = *bindings;
    return (uint16_t)type_bindings.count;
}

static VType record_tag(const VRecord *record) { return record->type; }

static VType find_alias(uint16_t module, CfStr name) {
    for (size_t i = 0; i < named_types.count; i++) {
        const VNamedType *alias = &named_types.data[i];
        if (alias->module == module && cf_str_eq(cf_str_cstr(alias->name), name))
            return (VType)(VT_ALIAS_BASE + i);
    }
    return VT_VOID;
}

static VType callback_tag(VType result, const VType *params, uint8_t count, VParameterMask mutable_params,
                          bool variadic, int at) {
    for (size_t i = 0; i < callbacks.count; i++) {
        const VCallback *type = &callbacks.data[i];
        if (type->result == result && type->count == count && same_parameter_mask(type->mutable_params, mutable_params) &&
            type->variadic == variadic &&
            (!count || !memcmp(type->params, params, count * sizeof(*params))))
            return (VType)(VT_CALLBACK_BASE + i);
    }
    if (callbacks.count >= VT_ARRAY_BASE - VT_CALLBACK_BASE) cf_die(at, "V: too many callback types");
    VCallback *data = V_RESERVE(callbacks, callbacks.count + 1, at, "V: cannot allocate callback types");
    VCallback *type = &data[callbacks.count];
    *type = (VCallback){.result = result, .count = count, .mutable_params = mutable_params, .variadic = variadic};
    if (count) memcpy(type->params, params, count * sizeof(*params));
    return (VType)(VT_CALLBACK_BASE + callbacks.count++);
}

static VToken token(const VParser *p) { return p->lex.token; }
static int kind(const VParser *p) { return p->lex.token.kind; }
static int line(const VParser *p) { return p->lex.token.line; }

static bool take(VParser *p, int k) {
    if (kind(p) != k) return false;
    v_advance(&p->lex);
    return true;
}

static VToken expect(VParser *p, int k, const char *what) {
    VToken found = token(p);
    if (!take(p, k)) cf_die(found.line, "V: expected %s", what);
    return found;
}

static bool word_token(VToken name) {
    return name.kind == V_NAME || (name.kind >= V_MODULE && name.kind <= V_AS &&
           name.text.len && isalpha((unsigned char)name.text.ptr[0]));
}

static VToken expect_member_name(VParser *p, const char *what) {
    VToken name = token(p);
    if (!word_token(name)) return expect(p, V_NAME, what);
    v_advance(&p->lex);
    return name;
}

static bool more_parameters(VParser *p) {
    return (take(p, ',') || p->lex.newline_before) && kind(p) != ')';
}

static int peek(const VParser *p) {
    VLexer next = p->lex;
    v_advance(&next);
    return next.token.kind;
}

static bool shared_modifier(const VParser *p) {
    return kind(p) == V_NAME && peek(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("shared"));
}

static void skip_block(VLexer *lex) {
    int start = lex->token.line;
    if (!v_skip_group(lex, '{')) cf_die(start, "V: unterminated block");
}

static void enter(VParser *p) {
    if (++p->depth > V_MAX_DEPTH) cf_die(line(p), "V: nesting limit exceeded");
}

static uint16_t emit(VParser *p, uint8_t op, uint8_t flags, uint8_t aux,
                     uint16_t a, uint16_t b, uint16_t c, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES) {
        CfStr name = functions[p->core - g_cf.cores].name;
        if (!name.len) name = cf_str_cstr(p->core->name);
        cf_die(line(p), "V: netlist node limit exceeded in '%.*s' (%u nodes in this function)",
               CF_STR_FMT(name), g_cf.node_count - p->core->start_node);
    }
    return cf_ir_append(op, flags, aux, a, b, c, imm);
}

static bool floating(VType type) {
    type = underlying(type);
    return type == VT_F32 || type == VT_F64;
}
static bool narrow_integer(VType type) {
    return type == VT_I8 || type == VT_BYTE || type == VT_I16 || type == VT_U16;
}

static unsigned integer_width(VType type) {
    switch (type) {
    case VT_I8: case VT_BYTE: return 8;
    case VT_I16: case VT_U16: return 16;
    case VT_INT: return cf_target_ilp32() ? 32 : 64;
    case VT_I32: case VT_RUNE: case VT_U32: return 32;
    case VT_I64: case VT_USIZE: return 64;
    default: return 0;
    }
}

static bool unsigned_word(VType type) { return type == VT_U32 || type == VT_RUNE; }

static bool unsigned_integer(VType type) {
    return type == VT_BYTE || type == VT_U16 || unsigned_word(type) || type == VT_USIZE;
}

static VType unsigned_integer_type(VType type) {
    switch (integer_width(type)) {
    case 8: return VT_BYTE;
    case 16: return VT_U16;
    case 32: return VT_U32;
    case 64: return VT_USIZE;
    default: return VT_VOID;
    }
}

static bool wide_integer(VType type) {
    return type == VT_I64 || type == VT_USIZE || unsigned_word(type);
}

static VType numeric_base(VType type) {
    VType base = underlying(type);
    return !enum_type(type) && (integer_width(base) || floating(base)) ? base : type;
}

static bool rune_integer_pair(VType a, VType b) {
    a = numeric_base(a);
    b = numeric_base(b);
    return (unsigned_word(a) && integer_width(b)) ||
           (unsigned_word(b) && integer_width(a));
}

static bool c_integer_conversion(VType target, VType source) {
    source = underlying(source);
    return integer_width(underlying(target)) && (integer_width(source) || source == VT_BOOL);
}

static bool vlib_scalar_receiver(VType type) {
    return type == VT_STRING || type == VT_BOOL || type == VT_POINTER || integer_width(type) || floating(type);
}

static bool fits_narrow_integer(VType type, int64_t value, bool explicit) {
    if (type == VT_I8) return value >= INT8_MIN && value <= INT8_MAX;
    if (type == VT_I16) return value >= INT16_MIN && value <= INT16_MAX;
    int64_t max = type == VT_U16 ? UINT16_MAX : UINT8_MAX;
    return value >= (explicit ? -max - 1 : 0) && value <= max;
}

static int64_t narrow_integer_value(VType type, int64_t value) {
    if (type == VT_I8 || type == VT_I16) return value;
    return type == VT_U16 ? (uint16_t)value : (uint8_t)value;
}

static bool c_pointer(VType type) {
    type = underlying(type);
    return type == VT_POINTER || type == VT_C_STRING || type == VT_NIL || pointer_type(type);
}

static uint8_t flags(VType type) {
    type = underlying(type);
    if (type == VT_F32) return FLAG_FLOAT | FLAG_F32;
    if (type == VT_F64) return FLAG_FLOAT;
    return type == VT_BOOL ? FLAG_BOOL : 0;
}

static uint16_t op(VParser *p, uint8_t code, uint16_t a, uint16_t b) {
    return emit(p, code, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
}

static VValue constant(VParser *p, VType type, int64_t n) {
    uint8_t attrs = FLAG_PURE | flags(type) | (!floating(type) && n >= 0 ? FLAG_NONNEG : 0);
    if (g_cf.node_count - p->core->start_node > MAX_NODES / 8) {
        uint32_t first = g_cf.node_count - 64;
        for (uint32_t i = g_cf.node_count; i-- > first;) {
            const Node *node = &g_cf.nodes[i];
            if (node->op == OP_LABEL) break;
            if (node->op == OP_CONST && node->flags == attrs && g_cf.consts[node->imm] == n)
                return (VValue){.type = type, .wire = (uint16_t)i};
        }
    }
    return (VValue){.type = type, .wire = emit(p, OP_CONST, attrs,
                                             0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(n))};
}

static int64_t float_bits(VType type, double value) {
    if (underlying(type) == VT_F32) {
        float narrow = (float)value;
        uint32_t bits;
        memcpy(&bits, &narrow, sizeof(bits));
        return bits;
    }
    int64_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static VValue float_constant(VParser *p, VType type, double value) {
    return constant(p, type, float_bits(type, value));
}

static VValue untyped_float_constant(VParser *p, double number) {
    VValue value = float_constant(p, VT_F64, number);
    value.untyped_float = true;
    return value;
}

static uint32_t label(VParser *p) {
    if (!g_cf.lib_mode && g_cf.label_count == STATIC_LABELS) g_cf.allow_buffer_growth = true;
    return cf_new_label(line(p));
}

static void branch(VParser *p, uint8_t code, uint16_t cond, uint32_t dest) {
    emit(p, code, 0, 0, cond, WIRE_NONE, WIRE_NONE, (int32_t)dest);
}

static void jump(VParser *p, uint32_t dest) { branch(p, OP_JMP, WIRE_NONE, dest); }
static void mark(VParser *p, uint32_t dest) { branch(p, OP_LABEL, WIRE_NONE, dest); }

static void retain_slot(VParser *p, uint16_t index) {
    p->retained_slots[index / 64] |= UINT64_C(1) << (index % 64);
}

static void retain_local_slots(VParser *p) {
    for (int i = p->local; i >= 0; i = p->locals[i].previous) {
        const VLocal *local = &p->locals[i];
        retain_slot(p, i);
        if (local->buffer_slot) retain_slot(p, local->buffer_slot - 1);
        if (local->string_size) retain_slot(p, local->string_size - 1);
        if (local->scalar_address_slot) retain_slot(p, local->scalar_address_slot - 1);
    }
}

static uint16_t typed_slot(VParser *p, VType type) {
    bool fp = floating(type);
    while (p->reuse_slot < p->reuse_end) {
        uint16_t index = p->reuse_slot++;
        const FlopSlot *slot = &p->core->slots[index];
        if (index != p->exit_slot && slot->is_fp == fp && slot->is_f32 == (underlying(type) == VT_F32) &&
            !(p->retained_slots[index / 64] & (UINT64_C(1) << (index % 64))))
            return index;
    }
    if (p->core->num_locals >= MAX_LOCALS) cf_die(line(p), "V: too many local slots");
    cf_flop_count(p->core, fp);
    return cf_add_core_slot(p->core, (FlopSlot){.is_fp = fp, .is_f32 = underlying(type) == VT_F32});
}

static uint16_t slot(VParser *p) { return typed_slot(p, VT_INT); }

static VValue read_slot(VParser *p, VType type, uint16_t index) {
    return (VValue){.type = type, .wire = emit(p, OP_FFLOP_RD, FLAG_PURE | flags(type), 0,
                                             WIRE_NONE, WIRE_NONE, WIRE_NONE, index)};
}

static void write_slot(VParser *p, uint16_t index, VValue value) {
    emit(p, OP_FFLOP_WR, flags(value.type), 0, value.wire, WIRE_NONE, WIRE_NONE, index);
}

static const char *type_name(VType type) {
    if (alias_type(type)) return alias_of(type)->name;
    if (record_type(type)) return record_of(type)->name;
    if (array_type(type)) return array_of(type).name;
    if (channel_type(type)) return channel_of(type)->name;
    if (type >= VT_THREAD_BASE && thread_type(type)) return threads.data[type - VT_THREAD_BASE].name;
    if (callback_type(type)) return "function";
    if (result_type(type)) return results.data[type - VT_RESULT_BASE].name;
    if (pointer_type(type)) return pointer_types.data[type - VT_POINTER_BASE].name;
    switch (type) {
    case VT_INT: return "int";
    case VT_I32: return "i32";
    case VT_BOOL: return "bool";
    case VT_STRING: return "string";
    case VT_F32: return "f32";
    case VT_F64: return "f64";
    case VT_USIZE: return "usize";
    case VT_I8: return "i8";
    case VT_BYTE: return "u8";
    case VT_I16: return "i16";
    case VT_U16: return "u16";
    case VT_I64: return "i64";
    case VT_U32: return "u32";
    case VT_RUNE: return "rune";
    case VT_C_STRING: return "&char";
    case VT_POINTER: return "voidptr";
    case VT_NIL: return "nil";
    case VT_ERROR: return "IError";
    case VT_NONE: return "none";
    case VT_THREAD: return "thread";

    default: return "void";
    }
}

static VType result_tag(VType payload, int at) {
    for (size_t i = 0; i < results.count; i++)
        if (results.data[i].payload == payload) return (VType)(VT_RESULT_BASE + i);
    if (results.count == VT_POINTER_BASE - VT_RESULT_BASE) cf_die(at, "V: too many result types");
    VResultType *data = V_RESERVE(results, results.count + 1, at, "V: cannot allocate result types");
    VResultType *result = &data[results.count];
    result->payload = payload;
    snprintf(result->name, sizeof(result->name), "!%s", payload == VT_VOID ? "" : type_name(payload));
    return (VType)(VT_RESULT_BASE + results.count++);
}

static VType channel_tag(VType element, int at) {
    for (size_t i = 0; i < channels.count; i++)
        if (channels.data[i].element == element) return (VType)(VT_CHANNEL_BASE + i);
    if (channels.count == VT_RESULT_BASE - VT_CHANNEL_BASE) cf_die(at, "V: too many channel types");
    VChannelType *data = V_RESERVE(channels, channels.count + 1, at, "V: cannot allocate channel types");
    VChannelType *channel = &data[channels.count];
    channel->element = element;
    int n = snprintf(channel->name, sizeof(channel->name), "chan %s", type_name(element));
    if (n < 0 || (size_t)n >= sizeof(channel->name)) cf_die(at, "V: channel type name is too long");
    return (VType)(VT_CHANNEL_BASE + channels.count++);
}

static VType pointer_tag(VToken name_token, unsigned depth, bool opaque, VType target) {
    char name[sizeof(pointer_types.data[0].name)];
    if (depth > V_MAX_DEPTH || depth >= sizeof(name)) cf_die(name_token.line, "V: pointer nesting too deep");
    memset(name, '&', depth);
    int n = snprintf(name + depth, sizeof(name) - depth, "%s%.*s", opaque ? "C." : "", CF_STR_FMT(name_token.text));
    if (n < 0 || (size_t)n >= sizeof(name) - depth) cf_die(name_token.line, "V: pointer type name is too long");
    for (size_t i = 0; i < pointer_types.count; i++) {
        const VPointerType *type = &pointer_types.data[i];
        if (type->target == target && type->depth == depth && !strcmp(type->name, name))
            return (VType)(VT_POINTER_BASE + i);
    }
    VType pointee = target;
    if (depth > 1) {
        bool c_string = depth == 2 && !opaque && !target && cf_str_eq(name_token.text, CF_STR_LIT("char"));
        pointee = c_string ? VT_C_STRING : pointer_tag(name_token, depth - 1, opaque, target);
    }
    if (pointer_types.count >= VT_CALLBACK_BASE - VT_POINTER_BASE) cf_die(name_token.line, "V: too many pointer types");
    VPointerType *data = V_RESERVE(pointer_types, pointer_types.count + 1, name_token.line, "V: cannot allocate pointer types");
    data[pointer_types.count] = (VPointerType){.target = target, .pointee = pointee, .depth = (uint8_t)depth};
    strcpy(data[pointer_types.count].name, name);
    return (VType)(VT_POINTER_BASE + pointer_types.count++);
}

static VType typed_pointer_tag(VType target, unsigned depth, int at) {
    if (!alias_type(target) && pointer_type(target)) {
        const VPointerType *inner = &pointer_types.data[target - VT_POINTER_BASE];
        if (inner->target) {
            depth += inner->depth;
            target = inner->target;
        }
    }
    const VRecord *shape = record_type(target) ? record_of(target) : NULL;
    if (shape && shape->module == V_C_NAMESPACE) {
        VToken name = {cf_str_cstr(shape->name + 2), V_NAME, at};
        VType pointer = pointer_tag(name, depth, true, VT_VOID);
        if (shape->opaque_c) pointer_types.data[pointer - VT_POINTER_BASE].c_typedef = true;
        return pointer;
    }
    VToken name = {cf_str_cstr(type_name(target)), V_NAME, at};
    return pointer_tag(name, depth, false, target);
}

static VType array_tag(VType element, uint32_t length, int at) {
    if (element == VT_VOID || element == VT_NIL || element == VT_NONE || result_type(element))
        cf_die(at, "V: unsupported array element type '%s'", type_name(element));
    for (size_t i = 0; i < arrays.count; i++)
        if (arrays.data[i].element == element && arrays.data[i].length == length) return (VType)(VT_ARRAY_BASE + i);
    if (arrays.count >= VT_THREAD_BASE - VT_ARRAY_BASE) cf_die(at, "V: too many array types");
    VArrayType *data = V_RESERVE(arrays, arrays.count + 1, at, "V: cannot allocate array types");
    const char *element_name = element == VT_USIZE ? "u64" : type_name(element);
    char prefix[sizeof("[4294967295]")] = "[]";
    if (length) snprintf(prefix, sizeof(prefix), "[%u]", length);
    size_t size = strlen(prefix) + strlen(element_name) + 1;
    char *name = malloc(size);
    if (!name) cf_die(at, "V: cannot allocate array type name");
    snprintf(name, size, "%s%s", prefix, element_name);
    data[arrays.count] = (VArrayType){.element = element, .length = length, .name = name};
    return (VType)(VT_ARRAY_BASE + arrays.count++);
}

static const VField map_owner_field = {.type = VT_POINTER, .offset = 16};

static bool supported_map_key(VType type) {
    while (array_type(type)) {
        VArrayType array = array_of(type);
        if (!array.length) return false;
        type = array.element;
    }
    type = underlying(type);
    return integer_width(type) || int128_type(type) || floating(type) || type == VT_BOOL || type == VT_STRING ||
           (type != VT_NIL && c_pointer(type));
}

static VType map_tag(VType key, VType value, int at) {
    if (!supported_map_key(key))
        cf_die(at, "V: unsupported map key type '%s'", type_name(key));
    VType keys = array_tag(key, 0, at), values = array_tag(value, 0, at);
    for (VType type = VT_RECORD_BASE; type < VT_RECORD_BASE + record_count; type++) {
        const VRecord *map = record_of(type);
        if (map->is_map && map->fields[0].type == keys && map->fields[1].type == values) return type;
    }
    VRecord *map = add_record(at);
    *map = (VRecord){.type = map->type, .size = 24, .alignment = 8, .module = V_MAX_MODULES,
                     .public = true, .has_array = true, .laid_out = true, .is_map = true};
    int n = snprintf(map->name, sizeof(map->name), "map[%s]%s", type_name(key), type_name(value));
    if (n < 0 || (size_t)n >= sizeof(map->name)) cf_die(at, "V: map type name is too long");
    add_field(map, (VField){.type = keys}, at);
    add_field(map, (VField){.type = values, .offset = 8}, at);
    add_field(map, map_owner_field, at);
    return map->type;
}

static void require_type(int at, VType expected, VValue value) {
    if (expected == VT_BOOL && underlying(value.type) == VT_BOOL) return;
    if (value.type != expected) cf_die(at, "V: expected %s, got %s", type_name(expected), type_name(value.type));
}

static bool is_int_zero(VValue value) {
    if (value.type != VT_INT) return false;
    const Node *node = &g_cf.nodes[value.wire];
    return node->op == OP_CONST && g_cf.consts[node->imm] == 0;
}

static VValue normalize_register(VParser *p, VValue value);
static bool c_abi_scalar(VType type);
static bool c_abi_type(VType type);
static int find_function(const VParser *p, uint16_t module, CfStr name, VType receiver);
static int field_index(const VRecord *record, CfStr name);
static int sum_variant_index(const VRecord *sum, VType type, CfStr spelling);
static VValue pack_sum(VParser *p, VType type, VValue value, int at);
static VValue pack_option(VParser *p, VType type, VValue value, int at);
static VValue default_value(VParser *p, VType type);
static VValue pack_interface(VParser *p, VType type, VValue value, int at, bool borrow);
static VValue pack_record_error(VParser *p, VValue value, int at);
static VValue foreign_callback_value(VParser *p, VValue value);
static VValue terminated_buffer_length(VParser *p, VValue pointer);
static VValue string_from_bytes(VParser *p, VValue pointer, VValue length, bool clone, bool borrow, int at);
static VValue borrow_array_view(VParser *p, VType type, VValue array);
static VValue retain_record_storage(VParser *p, VValue value, int at);
static bool narrowed_option(const VParser *p, VValue value);
static VValue narrow_option_member(VParser *p, VValue value);
static VValue narrow_variant_value(VParser *p, VValue value, int at);

static bool translated_file(const VParser *p) {
    return p->program->files[p->file].translated;
}

static bool accepts_c_null(const VFile *file) {
    return file->translated || v_is_c_file(file->path);
}

static uint16_t array_data(VParser *p, VValue array);

static VValue convert_anonymous(VParser *p, VType type, VValue value, int at);
static VValue load_field(VParser *p, VValue base, const VField *field);
static VType scalar_pointer_target(VType type);
static VValue convert_array_elements(VParser *p, VType type, VValue source, int at);

static bool compatible_callback_types(VType left, VType right, unsigned depth, bool translated) {
    if (underlying(left) == underlying(right)) return true;
    if (depth == V_MAX_DEPTH || !callback_type(left) || !callback_type(right)) return false;
    const VCallback *a = callback_of(left), *b = callback_of(right);
    if (a->count != b->count || a->variadic != b->variadic ||
        underlying(a->result) != underlying(b->result)) return false;
    for (uint8_t i = 0; i < a->count; i++) {
        VType x = underlying(a->params[i]), y = underlying(b->params[i]);
        bool mut = parameter_bit(a->mutable_params, i);
        if (mut != parameter_bit(b->mutable_params, i)) {
            if (!mut && x == VT_POINTER && record_type(y)) continue;
            return false;
        }
        if (x == y) continue;
        if (mut) return false;
        if ((x == VT_POINTER && c_pointer(y)) || (y == VT_POINTER && c_pointer(x))) continue;
        VType xt = single_pointer_target(x), yt = single_pointer_target(y);
        if (xt && yt && underlying(xt) == underlying(yt)) continue;
        if (translated && ((xt == VT_POINTER && callback_type(yt)) ||
                           (yt == VT_POINTER && callback_type(xt)))) continue;
        if (!compatible_callback_types(x, y, depth + 1, translated)) return false;
    }
    return true;
}

static bool compatible_callback(VType left, VType right, unsigned depth) {
    return compatible_callback_types(left, right, depth, false);
}

static VValue none_error(VParser *p);
static VValue compare(VParser *p, uint8_t cc, VValue a, VValue b);

static VValue widen_integer(VParser *p, VType type, VValue value);

static VValue int128_to_float(VParser *p, VType type, VValue value, int at);
static VValue float_to_int128(VParser *p, VType type, VValue value, int at);

static bool interface_has_mutable_field(const VRecord *record) {
    for (uint32_t i = 0; i < record->field_count; i++)
        if (record->fields[i].interface_field && record->fields[i].mutable) return true;
    return false;
}

/* Only the counter itself inherits the half-open interval. A calculation
 * involving the counter can exceed the bounds even in the first iteration. */
static bool range_counter_fits(VParser *p, const Node *node, VType type) {
    if (node->op != OP_FFLOP_RD) return false;
    for (int i = p->local; i >= 0; i = p->locals[i].previous) {
        if (i != node->imm) continue;
        const VLocal *local = &p->locals[i];
        if (!local->range_start) return false;
        int64_t low = g_cf.consts[g_cf.nodes[local->range_start - 1].imm];
        int64_t high = g_cf.consts[g_cf.nodes[local->range_end - 1].imm];
        return low < high && fits_narrow_integer(type, low, false) &&
               fits_narrow_integer(type, high - 1, false);
    }
    return false;
}

static void guard_or_panic(VParser *p, uint16_t valid, const char *message);
static VValue convert_tuple(VParser *p, VType type, VValue value, int at);

static VValue coerce(VParser *p, VType type, VValue value, int at, bool explicit) {
    if (option_type(value.type) && !option_type(type)) value = narrow_option_member(p, value);
    if (value.type == type) return value;
    if (tuple_type(type) && tuple_type(value.type) &&
        record_of(type)->field_count == record_of(value.type)->field_count)
        return convert_tuple(p, type, value, at);
    if (int128_type(value.type) && floating(type)) return int128_to_float(p, type, value, at);
    if (explicit && int128_type(type) && floating(value.type)) return float_to_int128(p, type, value, at);
    if (int128_type(type) && integer_width(numeric_base(value.type))) return widen_integer(p, type, value);
    if (explicit && int128_type(type) && int128_type(value.type)) {
        value.type = type;
        return value;
    }
    if (explicit && integer_width(type) && int128_type(value.type)) {
        VValue low = load_field(p, value, &(VField){.type = VT_USIZE});
        low.type = type;
        return normalize_register(p, low);
    }
    if (!explicit && value.iteration_address && single_pointer_target(type) == value.type)
        return (VValue){.type = type, .wire = value.iteration_address - 1};
    if (!explicit && value.pointer_identity && type && type == scalar_pointer_target(value.type))
        return load_field(p, value, &(VField){.type = type});
    if (record_type(type) && record_type(value.type)) {
        const VRecord *a = record_of(type), *b = record_of(value.type);
        if (a->anonymous_source && b->anonymous_source && a->field_count == b->field_count &&
            !a->is_union && !b->is_union) return convert_anonymous(p, type, value, at);
    }
    if (enum_type(type) && enum_identity(type) == enum_identity(value.type)) {
        value.type = type;
        return value;
    }
    if (underlying(type) == VT_ERROR) {
        if (value.type == VT_NONE) value = none_error(p);
        if (underlying(value.type) != VT_ERROR) value = pack_record_error(p, value, at);
        if (!value.type) cf_die(at, "V: value does not implement IError");
        value.type = type;
        return value;
    }
    if (channel_type(type) && channel_type(value.type) &&
        underlying(channel_of(type)->element) == underlying(channel_of(value.type)->element)) {
        value.type = type;
        return value;
    }
    if ((record_type(type) || array_type(type) ||
         underlying(type) == VT_STRING || underlying(type) == VT_BOOL) && underlying(type) == underlying(value.type)) {
        value.type = type;
        return value;
    }
    if (record_type(type) && underlying(type) == underlying(single_pointer_target(value.type))) {
        if (sum_type(type) && sum_variant_index(record_of(type), value.type, (CfStr){0}) >= 0)
            return pack_sum(p, type, value, at);
        value.type = type;
        value.addressable_record = true;
        if (record_of(type)->heap) value.stable_record = true;
        return value;
    }
    VType target = single_pointer_target(type);
    if (p->unsafe && type == VT_BYTE && value.type == VT_C_STRING && value.single_c_byte &&
        g_cf.nodes[value.wire].op == OP_STR_ADDR)
        return constant(p, type, (unsigned char)g_cf.str_pool[g_cf.nodes[value.wire].imm]);
    if (underlying(value.type) == VT_C_STRING && integer_width(underlying(target)) == 8) {
        value.type = type;
        return value;
    }
    if (explicit && p->unsafe && array_type(value.type) && array_of(value.type).length &&
        underlying(scalar_pointer_target(type)) == underlying(array_of(value.type).element))
        return (VValue){.type = type, .wire = array_data(p, value)};
    if (translated_file(p) && target && array_type(value.type) &&
        underlying(array_of(value.type).element) == underlying(target))
        return (VValue){.type = type, .wire = array_data(p, value)};
    if (underlying(type) == VT_C_STRING && integer_width(underlying(single_pointer_target(value.type))) == 8) {
        value.type = type;
        return value;
    }
    if (pointer_type(type) && pointer_type(value.type)) {
        const VPointerType *expected = &pointer_types.data[underlying(type) - VT_POINTER_BASE];
        const VPointerType *actual = &pointer_types.data[underlying(value.type) - VT_POINTER_BASE];
        unsigned width = integer_width(underlying(target));
        if ((width && integer_width(underlying(single_pointer_target(value.type))) &&
             (p->unsafe || width == integer_width(underlying(single_pointer_target(value.type))))) ||
            (expected->pointee && underlying(expected->pointee) == underlying(actual->pointee))) {
            value.type = type;
            if (explicit && alias_type(type) && (interface_type(target) || sum_type(target)))
                value.pointer_identity = false;
            return value;
        }
    }
    if (array_type(type) && type == array_pointer_target(value.type)) {
        guard_or_panic(p, value.wire, "nil array reference");
        value.type = type;
        return value;
    }
    if (interface_type(target) && target == value.type) {
        if (!value.stable_record) value = retain_record_storage(p, value, at);
        value.type = type;
        return value;
    }
    if (interface_type(target) &&
        (record_type(single_pointer_target(value.type)) ||
         (record_type(value.type) && (!interface_type(value.type) || record_of(value.type)->heap)) ||
         (interface_type(value.type) && value.addressable_record && value.writable))) {
        /* The interface header may outlive this call. Keep the concrete
         * receiver when it already has stable storage. */
        VValue view = pack_interface(p, target, value, at, value.stable_record);
        VValue storage = retain_record_storage(p, view, at);
        storage.type = type;
        storage.writable = value.writable;
        return storage;
    }
    if (record_type(value.type) && (record_of(value.type)->heap || value.addressable_record) &&
        underlying(target) == underlying(value.type)) {
        if (!value.addressable_record) value = retain_record_storage(p, value, at);
        value.type = type;
        return value;
    }
    if (underlying(type) == VT_ARRAY_VIEW && array_type(value.type) && !array_of(value.type).length)
        return borrow_array_view(p, type, value);
    if (map_type(type) && map_type(value.type)) {
        const VRecord *to = record_of(type), *from = record_of(value.type);
        if (underlying(array_of(to->fields[0].type).element) == underlying(array_of(from->fields[0].type).element) &&
            underlying(array_of(to->fields[1].type).element) == underlying(array_of(from->fields[1].type).element)) {
            value.type = type;
            return value;
        }
    }
    if (array_type(type) && array_type(value.type)) {
        VArrayType expected = array_of(type), actual = array_of(value.type);
        if (explicit && expected.length == actual.length && underlying(expected.element) == VT_POINTER &&
            pointer_type(actual.element)) {
            value.type = type;
            return value;
        }
        if (expected.length == actual.length && underlying(actual.element) == VT_C_STRING &&
            integer_width(underlying(single_pointer_target(expected.element))) == 8) {
            value.type = type;
            return value;
        }
        if (expected.length == actual.length &&
            underlying(expected.element) == underlying(actual.element)) {
            value.type = type;
            return value;
        }
        if (explicit && expected.length && !actual.length &&
            underlying(expected.element) == underlying(actual.element))
            return convert_array_elements(p, type, value, at);
        if (!expected.length) {
            if (actual.length && underlying(expected.element) == underlying(actual.element))
                return convert_array_elements(p, type, value, at);
            VType leaf = expected.element;
            while (array_type(leaf) && !array_of(leaf).length) leaf = array_of(leaf).element;
            if (interface_type(leaf) || sum_type(leaf))
                return convert_array_elements(p, type, value, at);
        }
    }
    if (option_type(type)) return pack_option(p, type, value, at);
    if (sum_type(type)) return pack_sum(p, type, value, at);
    if (interface_type(type)) {
        bool borrow = explicit && value.writable && value.stable_record && interface_has_mutable_field(record_of(type));
        return pack_interface(p, type, value, at, borrow);
    }
    if (callback_type(type) &&
        (compatible_callback_types(type, value.type, 0, translated_file(p)) || value.type == VT_NIL ||
         (explicit && underlying(value.type) == VT_POINTER))) {
        value.type = type;
        return value;
    }
    if (type == VT_POINTER && callback_type(value.type)) {
        value.type = type;
        return value;
    }
    if (type == VT_POINTER && (explicit || value.mutable_reference) && record_type(value.type) && value.addressable_record)
        return (VValue){.type = VT_POINTER, .wire = value.wire};
    if (explicit && enum_type(type) && !p->unsafe)
        cf_die(at, "V: conversions to enum types require unsafe");
    if (explicit && (alias_type(type) || alias_type(value.type))) {
        value.type = underlying(value.type);
        value = coerce(p, underlying(type), value, at, true);
        value.type = type;
        return value;
    }
    if (type == VT_RUNE || value.type == VT_RUNE) {
        if (value.type == VT_RUNE) value.type = VT_U32;
        bool int_to_rune = type == VT_RUNE && (value.type == VT_INT || value.type == VT_USIZE);
        value = coerce(p, type == VT_RUNE ? VT_U32 : type, value, at, explicit || int_to_rune);
        value.type = type;
        return value;
    }
    VType numeric_target = numeric_base(type), numeric_value = numeric_base(value.type);
    if (!enum_type(type) && !enum_type(value.type) &&
        (numeric_target != type || numeric_value != value.type)) {
        value.type = numeric_value;
        value = coerce(p, numeric_target, value, at, false);
        value.type = type;
        return value;
    }
    if (explicit && value.type == VT_BOOL && integer_width(type))
        return (VValue){.type = type, .wire = value.wire};
    if (explicit && type == VT_BOOL && (integer_width(value.type) || floating(value.type))) {
        if (!p->unsafe) cf_die(at, "V: casting a number to bool requires unsafe");
        return compare(p, CC_NE, value, constant(p, value.type, 0));
    }
    if (type == VT_I32 && (value.type == VT_INT || (explicit && integer_width(value.type)))) {
        const Node *node = &g_cf.nodes[value.wire];
        if (node->op == OP_CONST) return constant(p, type, (int32_t)g_cf.consts[node->imm]);
        return normalize_register(p, (VValue){.type = type, .wire = value.wire});
    }
    if ((type == VT_INT && value.type == VT_I32) ||
        ((type == VT_INT || type == VT_I32) && narrow_integer(value.type)) ||
        (type == VT_U16 && value.type == VT_BYTE) ||
        (type == VT_I16 && (value.type == VT_BYTE || value.type == VT_I8))) {
        value.type = type;
        return value;
    }
    if (explicit && (type == VT_I64 || type == VT_USIZE) && (c_pointer(value.type) || value.record_reference)) {
        value.type = type;
        return value;
    }
    if (explicit && c_pointer(type) && integer_width(value.type)) {
        value.type = type;
        return value;
    }
    if (type == VT_I64 && (value.type == VT_INT || value.type == VT_I32 || narrow_integer(value.type) ||
                          value.type == VT_U32 || value.type == VT_USIZE)) {
        value.type = type;
        return value;
    }
    if (type == VT_U32 &&
        (value.type == VT_INT || value.type == VT_I32 || narrow_integer(value.type) ||
         (explicit && (value.type == VT_I64 || value.type == VT_USIZE))))
        return (VValue){.type = VT_U32, .wire = op(p, OP_UXTW, value.wire, WIRE_NONE)};
    if (type == VT_INT && value.type == VT_U32) {
        const Node *node = &g_cf.nodes[value.wire];
        if (integer_width(type) == 64 || (node->op == OP_CONST && g_cf.consts[node->imm] <= INT32_MAX)) {
            value.type = VT_INT;
            return value;
        }
    }
    if (type == VT_INT && explicit &&
        (value.type == VT_U32 || value.type == VT_I64 || value.type == VT_USIZE))
        return normalize_register(p, (VValue){.type = type, .wire = value.wire});
    if (type == VT_BYTE && value.type == VT_U32)
        return normalize_register(p, (VValue){.type = VT_BYTE, .wire = value.wire});
    if (narrow_integer(type) && (value.type == VT_INT || value.type == VT_I32 || value.type == VT_U32 ||
        (explicit && (value.type == VT_I32 || narrow_integer(value.type) || value.type == VT_USIZE || value.type == VT_I64)))) {
        const Node *node = &g_cf.nodes[value.wire];
        if ((value.type == VT_INT || value.type == VT_I32 || (value.type == VT_U32 && !explicit)) && node->op == OP_CONST) {
            int64_t n = g_cf.consts[node->imm];
            if (!fits_narrow_integer(type, n, explicit))
                cf_die(at, "V: integer literal overflows %s", type_name(type));
            return constant(p, type, narrow_integer_value(type, n));
        }
        if (value.type == VT_INT && range_counter_fits(p, node, type)) {
            value.type = type;
            return value;
        }
        if (explicit)
            return normalize_register(p, (VValue){.type = type, .wire = value.wire});
    }
    uint8_t code;
    if ((type == VT_F32 || type == VT_F64) && (integer_width(value.type) || (explicit && value.type == VT_BOOL)))
        code = unsigned_integer(value.type) ? OP_UTOF : OP_ITOF;
    else if (type == VT_F64 && value.type == VT_F32) code = OP_F32_TO_F64;
    else if (type == VT_F32 && value.type == VT_F64) code = OP_F64_TO_F32;
    else if (type == VT_USIZE && integer_width(value.type) &&
             (explicit || unsigned_integer(value.type) ||
              (value.type != VT_I64 && g_cf.nodes[value.wire].op == OP_CONST &&
               g_cf.consts[g_cf.nodes[value.wire].imm] >= 0))) {
        value.type = type;
        return value;
    } else if ((underlying(type) == VT_POINTER && (c_pointer(value.type) || is_int_zero(value))) ||
               ((pointer_type(type) || underlying(type) == VT_C_STRING) && underlying(value.type) == VT_POINTER) ||
               (c_pointer(type) && (value.type == VT_NIL ||
                                    (is_int_zero(value) && accepts_c_null(&p->program->files[p->file])) ||
                                    (explicit && (c_pointer(value.type) || is_int_zero(value)))))) {
        value.type = type;
        return value;
    }
    else if (integer_width(type) && floating(value.type) && explicit) {
        uint8_t convert = unsigned_integer(type) ? OP_FTOU : OP_FTOI;
        uint16_t wide = emit(p, convert, FLAG_PURE | (flags(value.type) & FLAG_F32), 0,
                             value.wire, WIRE_NONE, WIRE_NONE, 0);
        return normalize_register(p, (VValue){.type = type, .wire = wide});
    } else {
        require_type(at, type, value);
        return value;
    }
    return (VValue){.type = type, .wire = emit(p, code, FLAG_PURE | flags(type), 0,
                                              value.wire, WIRE_NONE, WIRE_NONE, 0)};
}

static CType abi_type(VType type) {
    type = underlying(type);
    if (indirect_result(type) || array_type(type) || channel_type(type) || callback_type(type) || pointer_type(type) ||
        type == VT_POINTER || type == VT_NIL || type == VT_ERROR || thread_type(type))
        return (CType){.base = TY_VOID, .ptr_depth = 1};
    if (type == VT_C_STRING) return (CType){.base = TY_I8, .ptr_depth = 1};
    if (type == VT_RUNE) return (CType){.base = TY_U32};
    if (type == VT_INT) return (CType){.base = integer_width(type) == 32 ? TY_I32 : TY_I64};
    if (type == VT_I32) return (CType){.base = TY_I32};
    if (type == VT_I8) return (CType){.base = TY_I8};
    return (CType){.base = type, .ptr_depth = type == VT_STRING};
}

/* V int follows the target word size. C int stays 32 bits. */
static CType c_scalar_abi_type(VType type) {
    return abi_type(underlying(type) == VT_INT ? VT_I32 : type);
}

static CType c_callback_abi_type(VType type) {
    if (pointer_type(type)) {
        const VPointerType *pointer = &pointer_types.data[underlying(type) - VT_POINTER_BASE];
        VType target = underlying(pointer->target);
        if (target && c_abi_scalar(target)) {
            CType component = c_scalar_abi_type(target);
            component.ptr_depth = pointer->depth;
            return component;
        }
    }
    return c_scalar_abi_type(type);
}

static CType foreign_abi_type(VType type, int at) {
    CType abi = c_scalar_abi_type(type);
    if (!callback_type(type)) return abi;
    VCallback *callback = &callbacks.data[underlying(type) - VT_CALLBACK_BASE];
    if (!callback->c_signature) {
        FnSig signature = {.ret_type = c_callback_abi_type(callback->result), .num_params = callback->count,
                           .param_offset = cf_reserve_param_types(callback->count)};
        for (uint8_t i = 0; i < callback->count; i++)
            g_cf.param_types[signature.param_offset + i] = c_callback_abi_type(callback->params[i]);
        callback->c_signature = cf_append_fn_sig(signature, at);
    }
    abi.fn_sig = callback->c_signature;
    return abi;
}

static VValue normalize_register(VParser *p, VValue value) {
    VType type = underlying(value.type);
    if (type == VT_I32 || (type == VT_INT && cf_target_ilp32())) value.wire = op(p, OP_SXTW, value.wire, WIRE_NONE);
    if (type == VT_I8) value.wire = op(p, OP_SXTB, value.wire, WIRE_NONE);
    if (type == VT_I16) value.wire = op(p, OP_SXTH, value.wire, WIRE_NONE);
    if (type == VT_U16) value.wire = op(p, OP_UXTH, value.wire, WIRE_NONE);
    if (unsigned_word(type)) value.wire = op(p, OP_UXTW, value.wire, WIRE_NONE);
    if (type == VT_BOOL || type == VT_BYTE) {
        unsigned mask = type == VT_BOOL ? 1 : UINT8_MAX;
        value.wire = emit(p, OP_AND_IMM, FLAG_PURE | flags(type), 0,
                          value.wire, WIRE_NONE, WIRE_NONE, cf_add_const(mask));
    }
    return value;
}

static uint32_t reserve_stack(VParser *p, uint32_t size, uint32_t alignment) {
    /* A stack offset alone cannot increase the alignment of the frame base. */
    if (alignment > 8) {
        size += alignment - 1;
        alignment = 8;
    }
    uint32_t offset = (p->core->local_mem_bytes + alignment - 1) & ~(alignment - 1);
    if ((uint64_t)offset + size > INT32_MAX - 16u) cf_die(line(p), "V: local frame too large");
    p->core->local_mem_bytes = offset + size;
    return offset;
}

static uint32_t storage_alignment(VType type) {
    return record_type(type) ? record_of(type)->alignment : cf_type_align(abi_type(type));
}

static uint32_t align_size(uint32_t size, uint32_t alignment) {
    return (size + alignment - 1) & ~(alignment - 1);
}

static VValue stack_value(VParser *p, VType type, uint32_t offset) {
    return (VValue){.type = type, .wire = emit(p, OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE,
                                              WIRE_NONE, WIRE_NONE, (int32_t)offset)};
}

static VValue align_address(VParser *p, VValue address, uint32_t alignment) {
    if (alignment > 8) {
        address.wire = op(p, OP_ADD, address.wire, constant(p, VT_USIZE, alignment - 1).wire);
        address.wire = emit(p, OP_AND_IMM, FLAG_PURE, 0,
                            address.wire, WIRE_NONE, WIRE_NONE, cf_add_const(-(int64_t)alignment));
    }
    return address;
}

static VValue stack_record(VParser *p, VType type, uint32_t offset) {
    return align_address(p, stack_value(p, type, offset), record_of(type)->alignment);
}

static VValue new_record(VParser *p, VType type) {
    const VRecord *record = record_of(type);
    return stack_record(p, type, reserve_stack(p, record->size, record->alignment));
}

static uint8_t field_memory(VType type) {
    switch (underlying(type)) {
    case VT_F32: return MEM_F32;
    case VT_F64: return MEM_F64;
    case VT_INT: return cf_target_ilp32() ? MEM_I32 : MEM_I64;
    case VT_I32: return MEM_I32;
    case VT_I8: return MEM_I8;
    case VT_I16: return MEM_I16;
    case VT_U16: return MEM_U16;
    case VT_RUNE: case VT_U32: return MEM_U32;
    case VT_BOOL: case VT_BYTE: return MEM_U8;
    default: return MEM_I64; /* Word-sized values and borrowed pointers. */
    }
}

static VValue record_at(VParser *p, VValue base, VType type, uint32_t offset) {
    uint16_t wire = offset ? op(p, OP_ADD, base.wire, constant(p, VT_INT, offset).wire) : base.wire;
    return (VValue){.type = type, .wire = wire};
}

/* builtin.string contains a byte pointer, an int length and an int
 * literal marker. Scalar string expressions still travel as pointers. */
static uint32_t string_descriptor_size(void) {
    return cf_target_ilp32() ? 12 : 24;
}

static uint32_t element_stride(VType element);
static void init_array(VParser *p, VValue array, uint16_t data, VValue length);
static VValue snapshot_array(VParser *p, VValue array);
static uint16_t store_array_binding(VParser *p, VValue binding, VValue array, VValue owner);
static void replace_array_binding(VParser *p, VValue binding, VValue value);
static VValue native_call(VParser *p, const char *name, VType result,
                          const VValue *args, uint8_t count, uint8_t fixed);

static VValue shared_payload(VParser *p, VValue value, int at);

static VValue load_field(VParser *p, VValue base, const VField *field) {
    if (field->shared) {
        VValue data = load_field(p, base, &(VField){.type = VT_POINTER, .offset = field->offset});
        VValue value;
        if (array_type(field->type)) {
            data.type = field->type;
            value = snapshot_array(p, data);
            value.array_binding = data.wire + 1;
        } else value = load_field(p, data, &(VField){.type = field->type});
        value.shared_address = data.wire + 1;
        value.shared = value.writable = true;
        value.stable_record = value.addressable_record = record_type(field->type);
        return value;
    }
    if (field->array_binding) {
        VValue binding = record_at(p, base, field->type, field->offset);
        VValue value = snapshot_array(p, binding);
        value.writable = base.writable && field->mutable;
        if (value.writable) value.array_binding = binding.wire + 1;
        return value;
    }
    if (field->inline_array) {
        VValue value = stack_value(p, field->type, reserve_stack(p, V_ARRAY_HEADER, 8));
        VValue data = record_at(p, base, VT_POINTER, field->offset);
        init_array(p, value, data.wire, constant(p, VT_INT, array_of(field->type).length));
        value.writable = base.writable && field->mutable;
        return value;
    }
    if (record_type(field->type)) {
        VValue value = record_at(p, base, field->type, field->offset);
        value.global_record = base.global_record;
        value.writable = base.writable && field->mutable;
        return value;
    }
    uint8_t memory = field->packed_int ? MEM_I32 : field_memory(field->type);
    if (field->volatile_cell) memory |= MEM_AUX_VOLATILE;
    uint16_t wire = emit(p, OP_MEM_LD, (field->volatile_cell ? 0 : FLAG_PURE) | flags(field->type), memory,
                         base.wire, WIRE_NONE, WIRE_NONE, (int32_t)field->offset);
    bool reference = array_type(field->type) || record_type(single_pointer_target(field->type));
    VValue value = {.type = field->type, .wire = wire,
                    .writable = reference && base.writable && field->mutable};
    if (base.writable && field->mutable && alias_type(field->type) && uses_mutable_cell(field->type)) {
        value.scalar_address = record_at(p, base, VT_POINTER, field->offset).wire + 1;
        value.writable = true;
    }
    if (base.element_owner && array_type(field->type) && !array_of(field->type).length) {
        value.array_slot = base.wire + 1;
        value.element_owner = base.element_owner;
    }
    if (underlying(field->type) == VT_STRING)
        value.string_address = record_at(p, base, VT_POINTER, field->offset).wire + 1;
    if (field->sized_string) {
        VField size = {.type = VT_INT, .offset = field->offset + cf_type_size(abi_type(VT_POINTER))};
        value.string_size = load_field(p, base, &size).wire + 1;
    }
    return value;
}

static void copy_record(VParser *p, VValue to, VValue from);

static void copy_bytes(VParser *p, VValue to, VValue from, uint32_t size) {
    to.type = from.type = VT_POINTER;
    VValue args[] = {to, from, constant(p, VT_USIZE, size)};
    native_call(p, "memmove", VT_POINTER, args, 3, 3);
}

static void store_field(VParser *p, VValue base, const VField *field, VValue value) {
    if (field->shared) {
        VValue data = shared_payload(p, value, line(p));
        store_field(p, base, &(VField){.type = VT_POINTER, .offset = field->offset}, data);
        return;
    }
    if (field->array_binding) {
        p->array_scope_used = true;
        store_array_binding(p, record_at(p, base, field->type, field->offset), value, p->array_scope);
        return;
    }
    if (field->inline_array) {
        VArrayType array = array_of(field->type);
        VValue to = record_at(p, base, VT_POINTER, field->offset);
        VValue from = {.type = VT_POINTER, .wire = array_data(p, value)};
        copy_bytes(p, to, from, array.length * element_stride(array.element));
        return;
    }
    if (record_type(field->type)) {
        copy_record(p, record_at(p, base, field->type, field->offset), value);
        return;
    }
    uint8_t memory = field->packed_int ? MEM_I32 : field_memory(field->type);
    if (field->volatile_cell) memory |= MEM_AUX_VOLATILE;
    emit(p, OP_MEM_ST, flags(field->type), memory, base.wire,
         WIRE_NONE, value.wire, (int32_t)field->offset);
    if (field->sized_string) {
        VField size = {.type = VT_INT, .offset = field->offset + cf_type_size(abi_type(VT_POINTER))};
        VValue length = value.string_size ? (VValue){.type = VT_INT, .wire = value.string_size - 1}
                                          : constant(p, VT_INT, -1);
        store_field(p, base, &size, length);
        VField literal = {.type = VT_INT, .offset = size.offset + cf_type_size(abi_type(VT_INT))};
        store_field(p, base, &literal, constant(p, VT_INT, g_cf.nodes[value.wire].op == OP_STR_ADDR));
    }
}

static const VField array_field_owner = {.type = VT_POINTER, .offset = V_ARRAY_FIELD_OWNER};
static const VField array_field_writer = {.type = VT_POINTER, .offset = V_ARRAY_FIELD_WRITER};
static const VField array_element_size = {.type = VT_INT, .offset = V_ARRAY_ELEMENT_SIZE};
static const VField array_offset_field = {.type = VT_USIZE, .offset = V_ARRAY_OFFSET};
static const VField array_slice_marker = {.type = VT_POINTER, .offset = V_ARRAY_SLICE_MARKER};
static const VField array_has_slices = {.type = VT_BOOL};
static const VField array_external_data = {.type = VT_BOOL, .offset = V_ARRAY_EXTERNAL_DATA};
static const VField array_data_owner = {.type = VT_POINTER, .offset = V_ARRAY_DATA_OWNER};

static void clear_array_writers(VParser *p, VValue to, const VRecord *record, uint32_t offset) {
    if (!record->has_array || record->is_sum || record->is_union || record->type == VT_ARRAY_VIEW) return;
    for (uint32_t i = 0; i < record->field_count; i++) {
        const VField *field = &record->fields[i];
        if (field->array_binding) {
            VField writer = array_field_writer;
            writer.offset += offset + field->offset;
            store_field(p, to, &writer, constant(p, VT_POINTER, 0));
        } else if (!field->shared && record_type(field->type)) {
            clear_array_writers(p, to, record_of(field->type), offset + field->offset);
        }
    }
}

static void copy_record(VParser *p, VValue to, VValue from) {
    const VRecord *record = record_of(to.type);
    if (record->size >= 32 && !record->is_union && !record->is_sum && record->module != V_C_NAMESPACE) {
        cf_ir_copy_bytes(to.wire, from.wire, record->size, 8, 32, 0, 0);
        clear_array_writers(p, to, record, 0);
        return;
    }
    if (record->type == VT_ARRAY_VIEW || record->is_sum || record->is_union || record->is_interface ||
        record->module == V_C_NAMESPACE || record->pack || int128_type(record->type)) {
        copy_bytes(p, to, from, record->size);
        return;
    }
    for (uint32_t i = 0; i < record->field_count; i++) {
        const VField *field = &record->fields[i];
        if (field->array_binding) {
            VValue source = record_at(p, from, field->type, field->offset);
            VValue target = record_at(p, to, field->type, field->offset);
            store_array_binding(p, target, source, load_field(p, source, &array_field_owner));
        } else {
            store_field(p, to, field, load_field(p, from, field));
        }
    }
}

static const VField sum_tag_field = {.type = VT_INT, .packed_int = true};
static const VField interface_identity_field = {.type = VT_INT, .packed_int = true, .offset = 4};
static const VField interface_data_field = {.type = VT_POINTER, .offset = 8};

static VType interface_tag(VType type) {
    if (pointer_type(type)) {
        const VPointerType *pointer = &pointer_types.data[underlying(type) - VT_POINTER_BASE];
        if (pointer->depth == 1 && (record_type(pointer->target) || array_type(pointer->target))) return pointer->target;
    }
    return type;
}

/* Keep the declared tag for dispatch and type_name(). The second half of
 * the tag word holds the identity used by is, as and match. */
static VType interface_identity(VType type, int at) {
    if (enum_type(type)) return enum_identity(type);
    if (!array_type(type)) return underlying(type);
    VArrayType array = array_of(type);
    VType element = interface_identity(array.element, at);
    return element == array.element ? underlying(type) : array_tag(element, array.length, at);
}

static void remember_dynamic_tag(VDynamicTags *tags, VType tag, int at) {
    for (size_t i = 0; i < tags->count; i++)
        if (tags->data[i] == tag) return;
    V_RESERVE((*tags), tags->count + 1, at, "V: cannot record dynamic types");
    tags->data[tags->count++] = tag;
}

/* Type IDs occupy 31 bits. Preserve whether the caller supplied a struct
 * pointer in the high bit, independently of the method dispatch tag. */
#define V_BOXED_POINTER (UINT32_C(1) << 31)

static VValue interface_match_tag(VParser *p, VValue value) {
    VValue tag = load_field(p, value, &interface_identity_field);
    tag.wire = op(p, OP_AND, tag.wire, constant(p, VT_INT, INT32_MAX).wire);
    return tag;
}

static VValue interface_value(VParser *p, VType type, VType tag, VValue payload, bool reference) {
    remember_dynamic_tag(&interface_tags, tag, line(p));
    VValue value = new_record(p, type);
    store_field(p, value, &sum_tag_field, constant(p, VT_INT, tag));
    uint32_t identity = interface_identity(tag, line(p));
    if (reference) identity |= V_BOXED_POINTER;
    store_field(p, value, &interface_identity_field, constant(p, VT_INT, identity));
    VField field = {.type = payload.type, .offset = 8};
    if (cf_type_size(abi_type(payload.type)) < 8)
        store_field(p, value, &interface_data_field, constant(p, VT_POINTER, 0));
    store_field(p, value, &field, payload);
    return value;
}

static const VRecord *select_field(const VRecord *record, VToken name, VField *field);

static bool implementation_field(VType type, const VField *required, VField *actual, int at) {
    if (!record_type(type) || interface_type(type) || sum_type(type)) return false;
    VToken name = {required->name, V_NAME, at};
    return select_field(record_of(type), name, actual) && actual->type == required->type &&
           (!required->mutable || actual->mutable) && actual->inline_array == required->inline_array &&
           (!required->mutable || !required->array_binding || actual->array_binding);
}

/* Interface methods can use aliases on either side of the signature,
 * including inside an optional callback or a callback factory. */
static bool interface_signature_type(VType left, VType right, unsigned depth) {
    if (depth == V_MAX_DEPTH) return false;
    if (underlying(left) == underlying(right)) return enum_identity(left) == enum_identity(right);
    if (option_type(left) && option_type(right)) {
        VType a = record_of(left)->fields[0].type, b = record_of(right)->fields[0].type;
        return callback_type(a) && underlying(a) == underlying(b);
    }
    if (!callback_type(left) || !callback_type(right)) return false;
    const VCallback *a = callback_of(left), *b = callback_of(right);
    if (a->count != b->count || a->variadic != b->variadic ||
        !same_parameter_mask(a->mutable_params, b->mutable_params) ||
        !interface_signature_type(a->result, b->result, depth + 1)) return false;
    for (uint8_t i = 0; i < a->count; i++)
        if (!interface_signature_type(a->params[i], b->params[i], depth + 1)) return false;
    return true;
}

static const VField *interface_member_match(const VRecord *source, const VField *method) {
    int index = field_index(source, method->name);
    if (index < 0) return NULL;
    const VField *match = &source->fields[index];
    if (match->interface_field != method->interface_field) return NULL;
    if (method->interface_field)
        return match->type == method->type && (!method->mutable || match->mutable) ? match : NULL;
    return interface_signature_type(match->type, method->type, 0) && match->mutable == method->mutable &&
           (!match->unsafe_call || method->unsafe_call) ? match : NULL;
}

static VField interface_field_slot(const VField *field) {
    return (VField){.type = VT_POINTER, .offset = field->offset};
}

static VField interface_method_safety(const VField *method) {
    return (VField){.type = VT_BOOL, .offset = method->offset + 8};
}

typedef struct {
    int function;
    VType receiver;
    uint32_t offset;
    unsigned depth;
    bool ambiguous;
} VEmbeddedMethod;

static VEmbeddedMethod find_embedded_method(VParser *p, VType type, VToken name);

/* The receiver displacement fits beside the safety flag in each method slot.
 * The interface data pointer continues to identify the complete object. */
static VField interface_receiver_offset(const VField *method) {
    return (VField){.type = VT_U32, .offset = method->offset + 12};
}

static VValue interface_receiver(VParser *p, VValue value, const VField *method) {
    VField offset = interface_receiver_offset(method);
    VValue data = load_field(p, value, &interface_data_field);
    VValue displacement = load_field(p, value, &offset);
    data.wire = op(p, OP_ADD, data.wire, displacement.wire);
    /* Scalar adapters and enum reference methods need the address of the
     * inline value. No embedded field can have this displacement. */
    VValue inline_value = compare(p, CC_EQ, displacement, constant(p, VT_U32, UINT32_MAX));
    VValue address = record_at(p, value, VT_POINTER, interface_data_field.offset);
    data.wire = emit(p, OP_MUX, FLAG_PURE, 0, address.wire, data.wire, inline_value.wire, 0);
    return data;
}

static int specialize_interface_method(VParser *p, uint16_t module, CfStr name, VType receiver);

typedef enum {
    V_RECORD_CLONE, V_RECORD_TRANSFER, V_RECORD_SHARE, V_RECORD_EQUAL,
    V_RECORD_DISPLAY, V_RECORD_STR, V_SCALAR_STR, V_RECORD_TYPE_NAME, V_MAP_SET, V_MAP_INDEX,
    V_INTERFACE_CAST, V_ERROR_CAST,
} VRecordOperation;

static uint16_t record_helper(VType type, VRecordOperation operation, int at);

static int implementation_method(VParser *p, VType receiver, uint16_t module, const VField *method,
                                 uint32_t *offset, bool mutable_borrow) {
    /* Builtin scalar methods can have extra native arguments. Use the
     * interface adapter even when a direct call registered one earlier. */
    bool scalar = !enum_type(receiver) && vlib_scalar_receiver(underlying(receiver));
    bool direct_alias = alias_type(receiver) && !floating(underlying(receiver));
    int id = scalar && !direct_alias ? -1 : find_function(p, module, method->name, receiver);
    if (id < 0 && alias_type(receiver) && record_type(receiver)) {
        receiver = underlying(receiver);
        module = record_of(receiver)->module;
        id = find_function(p, module, method->name, receiver);
    }
    if (id < 0 && record_type(receiver) && record_of(receiver)->generic)
        id = specialize_interface_method(p, module, method->name, receiver);
    if (id < 0 && record_type(receiver)) {
        VToken name = {method->name, V_NAME, line(p)};
        VEmbeddedMethod promoted = find_embedded_method(p, receiver, name);
        if (promoted.ambiguous) return -1;
        if (offset) *offset = promoted.offset;
        id = promoted.function;
    }
    const VCallback *signature = callback_of(method->type);
    if (id < 0) {
        if (method->mutable || !cf_str_eq(method->name, CF_STR_LIT("str")) ||
            signature->count != 1 || signature->result != VT_STRING || signature->variadic) return -1;
        if (record_type(receiver)) return record_helper(receiver, V_RECORD_STR, line(p));
        if (scalar || enum_type(receiver)) {
            if (offset) *offset = UINT32_MAX;
            return record_helper(receiver, V_SCALAR_STR, line(p));
        }
        return -1;
    }
    const VFunction *function = &functions[id];
    VParameterMask expected = signature->mutable_params;
    if ((method->mutable || mutable_borrow) && parameter_bit(function->mutable_params, 0))
        set_parameter_bit(&expected, 0);
    if (!interface_signature_type(function->result, signature->result, 0) || function->param_count != signature->count ||
        function->variadic != signature->variadic ||
        (function->unsafe_call && !method->unsafe_call) ||
        !same_parameter_mask(function->mutable_params, expected) ||
        function->inactive)
        return -1;
    for (uint8_t i = 1; i < signature->count; i++)
        if (!interface_signature_type(function->params[i], signature->params[i], 0)) return -1;
    return id;
}

static VValue project_interface(VParser *p, VType type, VValue source, int at) {
    const VRecord *target = record_of(type), *original = record_of(source.type);
    VValue value = new_record(p, type);
    store_field(p, value, &sum_tag_field, load_field(p, source, &sum_tag_field));
    store_field(p, value, &interface_identity_field, load_field(p, source, &interface_identity_field));
    store_field(p, value, &interface_data_field, load_field(p, source, &interface_data_field));
    for (uint32_t i = 0; i < target->field_count; i++) {
        const VField *method = &target->fields[i];
        const VField *match = interface_member_match(original, method);
        if (!match)
            cf_die(at, "V: '%s' does not implement %s.%.*s", original->name, target->name, CF_STR_FMT(method->name));
        if (method->interface_field) {
            VField from = interface_field_slot(match), to = interface_field_slot(method);
            store_field(p, value, &to, load_field(p, source, &from));
            continue;
        }
        store_field(p, value, method, load_field(p, source, match));
        VField from = interface_receiver_offset(match), to = interface_receiver_offset(method);
        store_field(p, value, &to, load_field(p, source, &from));
        VField destination = interface_method_safety(method), source_safety = interface_method_safety(match);
        VValue unsafe_call = method->unsafe_call ? constant(p, VT_BOOL, true) : load_field(p, source, &source_safety);
        store_field(p, value, &destination, unsafe_call);
    }
    value.writable = source.writable;
    return value;
}


static VValue copy_array_value(VParser *p, VValue value, VValue owner, VRecordOperation operation);
static VValue transfer_array_value(VParser *p, VValue value, VValue owner);
static VValue application_allocations(VParser *p, int at);

static VValue bind_interface(VParser *p, VType type, VValue payload, int at, bool borrow, bool reference);

static VValue pack_interface(VParser *p, VType type, VValue payload, int at, bool borrow) {
    if (payload.type == VT_NIL) return default_value(p, type);
    if (interface_type(payload.type)) return project_interface(p, type, payload, at);
    bool reference = record_type(single_pointer_target(payload.type));
    if (record_type(payload.type)) {
        const VRecord *record = record_of(payload.type);
        if (!record->is_option && !record->is_sum && !record->is_tuple &&
            record->type != VT_ARRAY_VIEW && record->module != V_C_NAMESPACE) {
            VType pointer = typed_pointer_tag(payload.type, 1, at);
            if (!borrow) payload = retain_record_storage(p, payload, at);
            payload.type = pointer;
        }
    }
    if (pointer_type(payload.type)) {
        const VPointerType *ptr = &pointer_types.data[underlying(payload.type) - VT_POINTER_BASE];
        if (ptr->depth == 2 && record_type(ptr->target)) {
            guard_or_panic(p, payload.wire, "cannot box a nil pointer slot");
            payload = load_field(p, payload, &(VField){.type = ptr->pointee});
        }
    }
    if (array_type(single_pointer_target(payload.type))) {
        guard_or_panic(p, payload.wire, "cannot box a nil array reference");
        payload.type = single_pointer_target(payload.type);
    }
    if (array_type(payload.type))
        payload = copy_array_value(p, payload, application_allocations(p, at), V_RECORD_SHARE);
    if (record_type(payload.type) || result_type(payload.type) ||
        payload.type == VT_VOID || payload.type == VT_NONE)
        cf_die(at, "V: interface '%s' requires a scalar or an existing pointer", type_name(type));
    return bind_interface(p, type, payload, at, borrow, reference);
}

/* A dynamic cast can reuse the boxed payload without taking ownership again. */
static VValue bind_interface(VParser *p, VType type, VValue payload, int at, bool borrow, bool reference) {
    VType tag = interface_tag(payload.type);
    VValue value = interface_value(p, type, tag, payload, reference);
    value.writable = payload.writable;
    const VRecord *interface = record_of(type);
    for (uint32_t i = 0; i < interface->field_count; i++) {
        const VField *method = &interface->fields[i];
        bool array = array_type(tag);
        bool scalar = vlib_scalar_receiver(underlying(tag));
        if (!scalar && !array && (!record_type(tag) || tag == payload.type))
            cf_die(at, "V: interface '%s' requires a pointer to a struct with methods", interface->name);
        if (method->interface_field) {
            VField actual;
            VType layout = array && !array_of(tag).length ? VT_ARRAY_VIEW : tag;
            if (!implementation_field(layout, method, &actual, at))
                cf_die(at, "V: '%s' does not implement field %s.%.*s", type_name(tag), interface->name,
                       CF_STR_FMT(method->name));
            /* Keep an address into the boxed or borrowed receiver. An immutable
             * dynamic array field already holds a pointer to its header. */
            VField slot = interface_field_slot(method);
            uint32_t done = label(p);
            store_field(p, value, &slot, constant(p, VT_POINTER, 0));
            branch(p, OP_BRZ, payload.wire, done);
            VValue address = record_at(p, payload, VT_POINTER, actual.offset);
            if (method->array_binding && !actual.array_binding) address = load_field(p, payload, &actual);
            store_field(p, value, &slot, address);
            mark(p, done);
            continue;
        }
        uint16_t module = alias_type(tag) ? alias_of(tag)->module :
                          array || scalar ? V_BUILTIN_NAMESPACE : record_of(tag)->module;
        uint32_t displacement = 0;
        int id = -1;
        if (alias_type(payload.type) && pointer_type(payload.type))
            id = implementation_method(p, payload.type, alias_of(payload.type)->module, method, &displacement, borrow);
        if (id < 0) id = implementation_method(p, tag, module, method, &displacement, borrow && payload.writable);
        if (id >= 0 && (enum_type(tag) || (scalar && alias_type(tag))) &&
            (functions[id].borrow_receiver || parameter_bit(functions[id].mutable_params, 0)))
            displacement = UINT32_MAX;
        VField offset = interface_receiver_offset(method);
        store_field(p, value, &offset, constant(p, VT_U32, displacement));
        if (id < 0)
            cf_die(at, "V: '%s' does not implement %s.%.*s", type_name(payload.type), interface->name,
                   CF_STR_FMT(method->name));
        VValue callable = {.type = method->type,
            .wire = emit(p, OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, id)};
        store_field(p, value, method, callable);
        VField safety = interface_method_safety(method);
        store_field(p, value, &safety, constant(p, VT_BOOL, method->unsafe_call || functions[id].unsafe_call));
    }
    return value;
}

static int sum_variant_index(const VRecord *sum, VType type, CfStr spelling) {
    int match = -1;
    CfStr canonical = cf_str_cstr(type_name(type));
    for (uint8_t i = 0; i < sum->field_count; i++) {
        if (sum->fields[i].type != type) continue;
        if (spelling.len && cf_str_eq(sum->fields[i].name, spelling)) return i;
        if (match < 0 || cf_str_eq(sum->fields[i].name, canonical)) match = i;
    }
    if (match >= 0) return match;
    /* An explicit alias variant has its own tag. Only fall back when
     * the underlying type identifies a single variant. */
    for (uint8_t i = 0; i < sum->field_count; i++) {
        if (underlying(sum->fields[i].type) != underlying(type)) continue;
        if (match >= 0) return -1;
        match = i;
    }
    return match;
}

static VValue sum_value(VParser *p, VType type, VValue payload, int variant) {
    VValue value = new_record(p, type);
    store_field(p, value, &sum_tag_field, constant(p, VT_INT, variant));
    store_field(p, value, &record_of(type)->fields[variant], payload);
    return value;
}

static VValue pack_sum(VParser *p, VType type, VValue payload, int at) {
    const VRecord *sum = record_of(type);
    int variant = sum_variant_index(sum, payload.type, payload.numeric_spelling);
    /* Prefer a pointer variant over implicit dereferencing. */
    VType target = single_pointer_target(payload.type);
    if (variant < 0 && target && (record_type(target) || array_type(target) || scalar_pointer_target(payload.type))) {
        variant = sum_variant_index(sum, target, (CfStr){0});
        if (variant >= 0) {
            guard_or_panic(p, payload.wire, "cannot convert a nil reference to a sum value");
            if (record_type(target) || array_type(target))
                payload = record_at(p, payload, target, 0);
            else
                payload = load_field(p, payload, &(VField){.type = target});
        }
    }
    if (variant < 0 && (payload.type == VT_NIL || array_type(payload.type))) {
        for (uint32_t i = 0; i < sum->field_count; i++) {
            VType candidate = sum->fields[i].type;
            if (payload.type == VT_NIL) {
                if (!c_pointer(candidate)) continue;
            } else {
                if (!array_type(candidate) || array_of(candidate).length) continue;
                VType element = array_of(candidate).element;
                if (!sum_type(element) ||
                    sum_variant_index(record_of(element), array_of(payload.type).element, (CfStr){0}) < 0) continue;
            }
            if (variant >= 0) cf_die(at, "V: ambiguous variant of '%s', use an explicit cast", sum->name);
            variant = (int)i;
        }
        if (variant >= 0) payload = coerce(p, sum->fields[variant].type, payload, at, false);
    }
    if (variant < 0 && callback_type(payload.type) && !alias_type(payload.type)) {
        for (uint32_t i = 0; i < sum->field_count; i++) {
            if (underlying(sum->fields[i].type) != payload.type) continue;
            if (variant >= 0)
                cf_die(at, "V: callback matches several variants of '%s', use an explicit alias", sum->name);
            variant = (int)i;
        }
        if (variant >= 0) payload.type = sum->fields[variant].type;
    }
    if (variant < 0) cf_die(at, "V: '%s' is not a variant of '%s'", type_name(payload.type), sum->name);
    return sum_value(p, type, payload, variant);
}

static VValue option_payload_value(VParser *p, const VField *field, VValue payload, int at) {
    if (single_pointer_target(field->type) == payload.type && record_type(payload.type)) {
        if (!payload.stable_record && !payload.addressable_record)
            payload = retain_record_storage(p, payload, at);
        payload.type = field->type;
    }
    return coerce(p, field->type, payload, at, false);
}

static VValue pack_option(VParser *p, VType type, VValue payload, int at) {
    const VField *field = &record_of(type)->fields[0];
    /* A sum may take the entire option as a variant, including none. */
    if (option_type(payload.type) && !option_type(field->type) &&
        !(sum_type(field->type) && sum_variant_index(record_of(field->type), payload.type, (CfStr){0}) >= 0)) {
        const VField *source = &record_of(payload.type)->fields[0];
        if (!source->type || !field->type) cf_die(at, "V: incompatible void option conversion");
        VValue value = new_record(p, type);
        VValue tag = load_field(p, payload, &sum_tag_field);
        store_field(p, value, &sum_tag_field, tag);
        /* The payload of none is uninitialized. Convert only on the present path. */
        uint32_t done = label(p);
        branch(p, OP_BRZ, tag.wire, done);
        VValue item = option_payload_value(p, field, load_field(p, payload, source), at);
        store_field(p, value, field, item);
        mark(p, done);
        return value;
    }
    bool present = payload.type != VT_NONE;
    /* A literal zero initializes a present null pointer, not an absent option. */
    if (pointer_type(field->type) && is_int_zero(payload)) payload.type = VT_NIL;
    if (present) payload = option_payload_value(p, field, payload, at);
    VValue value = new_record(p, type);
    store_field(p, value, &sum_tag_field, constant(p, VT_INT, present));
    if (present && field->type != VT_VOID) store_field(p, value, field, payload);
    return value;
}

/* A plain value passed to mut ?T has a temporary option binding but
 * its payload aliases the caller. Only the argument slot uses this tag.
 * Replacing the binding stores a normal option and ends the borrow. */
enum { V_OPTION_BORROWED = 2 };

static VValue borrow_option_payload(VParser *p, VType type, VValue payload) {
    VValue option = new_record(p, type);
    store_field(p, option, &sum_tag_field, constant(p, VT_INT, V_OPTION_BORROWED));
    VField address = {.type = VT_POINTER, .offset = record_of(type)->fields[0].offset};
    store_field(p, option, &address, payload);
    return option;
}

static VValue read_mutable_option(VParser *p, VValue option) {
    const VField *field = &record_of(option.type)->fields[0];
    VValue tag = load_field(p, option, &sum_tag_field);
    VValue borrowed = compare(p, CC_EQ, tag, constant(p, VT_INT, V_OPTION_BORROWED));
    VValue payload = record_at(p, option, field->type, field->offset);
    VValue ref = load_field(p, payload, &(VField){.type = VT_POINTER});
    payload.wire = emit(p, OP_MUX, FLAG_PURE, 0, ref.wire, payload.wire, borrowed.wire, 0);
    /* Reads and copies must never expose the internal tag or the borrowed
     * pointer. Keep the original addresses for mutation and forwarding. */
    VValue value = new_record(p, option.type);
    uint32_t done = label(p);
    branch(p, OP_BRZ, borrowed.wire, done);
    store_field(p, value, &sum_tag_field, constant(p, VT_INT, 1));
    store_field(p, value, field, load_field(p, payload, &(VField){.type = field->type}));
    mark(p, done);
    value.wire = emit(p, OP_MUX, FLAG_PURE, 0, value.wire, option.wire, borrowed.wire, 0);
    value.option_address = option.wire + 1;
    value.payload_address = payload.wire + 1;
    return value;
}

static VValue load_option_payload(VParser *p, VValue option) {
    if (void_option(option.type)) return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
    if (option.payload_address) {
        VValue address = {.type = VT_POINTER, .wire = option.payload_address - 1, .writable = true};
        return load_field(p, address, &(VField){.type = record_of(option.type)->fields[0].type, .mutable = true});
    }
    return load_field(p, option, &record_of(option.type)->fields[0]);
}

static const VField result_error_field = {.type = VT_ERROR};
static const VField result_string_size = {.type = VT_INT, .packed_int = true, .offset = 16};

static VField result_payload_field(VType payload) {
    return (VField){.type = payload, .offset = 8};
}

static VValue result_record_payload(VParser *p, VValue result, VType payload) {
    return record_at(p, result, payload, align_size(8, storage_alignment(payload)));
}

static VValue load_result_payload(VParser *p, VValue result) {
    VType payload = result_payload_type(result.type);
    if (payload == VT_VOID) return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
    if (record_type(payload)) return result_record_payload(p, result, payload);
    VField field = result_payload_field(payload);
    VValue value = load_field(p, result, &field);
    if (underlying(payload) == VT_STRING)
        value.string_size = load_field(p, result, &result_string_size).wire + 1;
    return value;
}

static void store_result_payload(VParser *p, VValue result, VValue payload) {
    if (payload.type == VT_VOID) return;
    if (record_type(payload.type)) {
        copy_record(p, result_record_payload(p, result, payload.type), payload);
    } else {
        VField field = result_payload_field(payload.type);
        store_field(p, result, &field, payload);
        if (underlying(payload.type) == VT_STRING) {
            VValue size = payload.string_size ? (VValue){.type = VT_INT, .wire = payload.string_size - 1}
                                              : constant(p, VT_INT, -1);
            store_field(p, result, &result_string_size, size);
        }
    }
}

static uint32_t result_storage_size(VType type, uint32_t *alignment) {
    VType payload = result_payload_type(type);
    uint32_t size = record_type(payload) ? record_of(payload)->size : cf_type_size(abi_type(payload));
    if (underlying(payload) == VT_STRING) size += 4;
    *alignment = storage_alignment(payload);
    if (*alignment < 8) *alignment = 8;
    return *alignment + size;
}

static VValue new_result(VParser *p, VType type) {
    uint32_t alignment;
    uint32_t size = result_storage_size(type, &alignment);
    uint32_t offset = reserve_stack(p, size, alignment);
    return align_address(p, stack_value(p, type, offset), alignment);
}

static VValue snapshot_record(VParser *p, VValue from) {
    VValue to = new_record(p, from.type);
    copy_record(p, to, from);
    return to;
}

static bool contains_narrowing(uint32_t root, uint32_t id);

static int find_local(const VParser *p, CfStr name) {
    for (int i = p->local; i >= 0; i = p->locals[i].previous)
        if (cf_str_eq(name, p->locals[i].name) ||
            (p->locals[i].initializer_index && cf_str_eq(name, CF_STR_LIT("it")))) {
            if (p->locals[i].projection && !contains_narrowing(p->narrowing, p->locals[i].projection)) continue;
            return i;
        }
    return -1;
}

static uint16_t bind_local(VParser *p, VToken name, VType type, bool mutable, bool iteration) {
    int previous = find_local(p, name.text);
    if (previous >= 0 && !p->locals[previous].implicit &&
        p->locals[previous].block_depth >= p->block_depth)
        cf_die(name.line, "V: redefinition of '%.*s'", CF_STR_FMT(name.text));
    uint16_t index = typed_slot(p, type);
    if (!cf_str_eq(name.text, CF_STR_LIT("_"))) {
        p->locals[index] = (VLocal){.name = name.text, .previous = p->local, .type = type,
                                    .block_depth = p->block_depth ? p->block_depth : 1, .mutable = mutable};
        p->local = index;
    }
    return index;
}

static uint16_t add_local(VParser *p, VToken name, VType type, bool mutable) {
    return bind_local(p, name, type, mutable, false);
}

static void write_buffer_storage(VParser *p, uint16_t slot, VValue value) {
    VValue storage = value.buffer_storage ? (VValue){.type = VT_POINTER, .wire = value.buffer_storage - 1}
                                         : constant(p, VT_POINTER, 0);
    write_slot(p, slot - 1, storage);
}

static void write_string_size(VParser *p, uint16_t slot, VValue value) {
    VValue size = value.string_size ? (VValue){.type = VT_INT, .wire = value.string_size - 1}
                                    : constant(p, VT_INT, -1);
    write_slot(p, slot - 1, size);
}

static VAddressedName *addressed_name(CfStr name) {
    for (size_t i = 0; i < addressed_names.count; i++)
        if (cf_str_eq(name, addressed_names.data[i].name)) return &addressed_names.data[i];
    return NULL;
}

static VAddressedName *mark_addressed_name(VToken name) {
    VAddressedName *known = addressed_name(name.text);
    if (known) return known;
    VAddressedName *names = V_RESERVE(addressed_names, addressed_names.count + 1, name.line,
                                      "V: cannot collect address-taken locals");
    known = &names[addressed_names.count++];
    *known = (VAddressedName){.name = name.text};
    return known;
}

static bool array_escapes(CfStr name) {
    for (size_t i = 0; i < escaping_arrays.count; i++)
        if (cf_str_eq(name, escaping_arrays.data[i])) return true;
    return false;
}

static bool has_runtime(void) {
    return g_cf.main_core_id >= 0 || (g_cf.cli_flags & CLI_SHARED);
}

static bool retain_local_record(VType type, const VAddressedName *addressed) {
    const VRecord *record = record_of(type);
    return has_runtime() &&
           (record->heap || (addressed && (addressed->field ||
                                       ((addressed->explicit_address || (!record->is_sum && !record->is_map)) &&
                                        underlying(type) != VT_ARRAY_VIEW))));
}

static VValue scalar_local_address(VParser *p, const VLocal *local) {
    if (local->scalar_address_slot) return read_slot(p, VT_POINTER, local->scalar_address_slot - 1);
    return stack_value(p, VT_POINTER, local->scalar_offset - 1);
}

static void init_scalar_local(VParser *p, uint16_t index, VValue value, bool explicit_address) {
    uint32_t size = cf_type_size(abi_type(value.type));
    VLocal *local = &p->locals[index];
    local->scalar_offset = reserve_stack(p, size, size) + 1;
    VValue address = stack_value(p, VT_POINTER, local->scalar_offset - 1);
    store_field(p, address, &(VField){.type = value.type, .volatile_cell = local->volatile_cell}, value);
    if (explicit_address && has_runtime()) {
        uint16_t storage = typed_slot(p, VT_POINTER);
        write_slot(p, storage, address);
        local->scalar_address_slot = storage + 1;
    }
}

static VValue local_value(VParser *p, int index) {
    VSortOrder *order = p->sort_order;
    if (order) {
        if (index == order->a) order->operands[order->side] |= 1;
        if (index == order->b) order->operands[order->side] |= 2;
    }
    const VLocal *local = &p->locals[index];
    if (local->element_borrow)
        cf_die(line(p), "V: a local array element reference can only be dereferenced");
    if (local->scalar_offset) {
        VValue address = scalar_local_address(p, local);
        VValue value = load_field(p, address, &(VField){.type = local->type, .volatile_cell = local->volatile_cell});
        value.pointer_identity = local->reference_parameter;
        if (local->mutable && alias_type(local->type)) value.scalar_address = address.wire + 1;
        value.writable = local->mutable;
        return value;
    }
    bool indirect = local->element_ref || underlying(local->type) == VT_STRING;
    VValue value = read_slot(p, indirect ? VT_POINTER : local->type, index);
    if (indirect) {
        uint16_t address = value.wire;
        value.element_owner = local->element_owner;
        value = load_field(p, value, &(VField){.type = local->type});
        if (local->iteration_ref && p->unsafe) value.iteration_address = address + 1;
        if (local->mutable && alias_type(local->type)) value.scalar_address = address + 1;
    } else if (local->mutable && enum_type(local->type)) {
        value.enum_slot = index + 1;
    }
    /* A later mutation can update the binding's header in place. */
    if (local->array_binding || local->borrowed_array) {
        uint16_t binding = value.wire;
        value = snapshot_array(p, value);
        value.array_binding = binding + 1;
    }
    value.borrowed_array = local->borrowed_array && local->array_parameter;
    bool borrowed_option = local->borrowed_record && local->mutable && option_type(local->type);
    if (borrowed_option) {
        VType payload = record_of(local->type)->fields[0].type;
        if (payload && !array_type(payload) && (!record_type(payload) || record_of(payload)->size))
            value = read_mutable_option(p, value);
    }
    value.borrowed_option = borrowed_option;
    value.reflected_option = p->comptime_field && option_type(local->type);
    value.numeric_spelling = local->numeric_spelling;
    value.failure = local->implicit && cf_str_eq(local->name, CF_STR_LIT("err"));
    value.local_method = local->local_method;
    value.addressable_record = local->addressable_record;
    value.record_reference = local->borrowed_record;
    value.iteration_ref = local->iteration_ref;
    value.shared = local->shared;
    if (local->shared) value.shared_address = read_slot(p, VT_POINTER, index).wire + 1;
    value.stable_record = local->stable_record;
    value.sort_reference = local->sort_reference;
    value.pointer_identity = local->reference_parameter;
    value.mutable_reference = local->mutable_parameter && (local->reference_parameter || local->borrowed_record);
    if (underlying(local->type) == VT_STRING) {
        value.string_binding = (uint16_t)index + 1;
    }
    if (local->string_size)
        value.string_size = read_slot(p, VT_INT, local->string_size - 1).wire + 1;
    if (local->buffer_slot) value.buffer_storage = read_slot(p, VT_POINTER, local->buffer_slot - 1).wire + 1;
    value.writable = local->mutable;
    return value;
}

static VValue snapshot_fixed_array(VParser *p, VValue value);
static VValue retain_local_array(VParser *p, VValue value, int at, bool retain_backing);
static VValue new_array_binding(VParser *p, VValue array, VValue owner);

static void init_string_local(VParser *p, uint16_t index, VValue value) {
    uint32_t offset = reserve_stack(p, 8, 8);
    p->locals[index].string_offset = offset;
    VValue storage = stack_value(p, VT_POINTER, offset);
    store_field(p, storage, &(VField){.type = value.type}, value);
    write_slot(p, index, storage);
    VLocal *local = &p->locals[index];
    if (local->mutable || value.string_size) {
        local->string_size = typed_slot(p, VT_INT) + 1;
        write_string_size(p, local->string_size, value);
    }
}

/* Taking a value from a mutable element or slice must not preserve its live header. */
static VValue snapshot_array_value(VParser *p, VValue value) {
    return (value.array_slot || value.slice_view) && array_type(value.type) ? snapshot_array(p, value) : value;
}

static VValue clone_bound_slice(VParser *p, VValue value, bool mutable);

static void bind_value(VParser *p, VToken name, bool mutable, VValue value, bool iteration) {
    if (value.type == VT_VOID) cf_die(name.line, "V: declaration needs a value");
    if (result_type(value.type)) cf_die(name.line, "V: handle the result with or or !");
    if (value.type == VT_NONE) cf_die(name.line, "V: none requires an option type");
    if (cf_str_eq(name.text, CF_STR_LIT("_"))) return;
    if (value.type == VT_NIL) value.type = VT_POINTER;
    value = clone_bound_slice(p, value, mutable);
    uint16_t index = bind_local(p, name, value.type, mutable, iteration);
    p->locals[index].numeric_spelling = value.numeric_spelling;
    p->locals[index].local_method = value.local_method;
    if (!mutable && !iteration && (integer_width(value.type) || value.type == VT_BOOL)) {
        const Node *node = &g_cf.nodes[value.wire];
        if (node->op == OP_CONST) p->locals[index].constant_index = node->imm + 1;
        else if (node->op == OP_FFLOP_RD && node->imm < index && p->locals[node->imm].type == value.type)
            p->locals[index].constant_index = p->locals[node->imm].constant_index;
    }
    if (underlying(value.type) == VT_STRING) {
        if (!mutable && g_cf.nodes[value.wire].op == OP_STR_ADDR)
            p->locals[index].literal_path = g_cf.nodes[value.wire].imm + 1;
        else if (!mutable && value.string_binding && value.string_binding != V_STRING_MEMBER)
            p->locals[index].literal_path = p->locals[value.string_binding - 1].literal_path;
        init_string_local(p, index, value);
        return;
    }
    VAddressedName *addressed = addressed_name(name.text);
    if (uses_mutable_cell(value.type) && addressed) {
        init_scalar_local(p, index, value, addressed->explicit_address ||
                          (c_pointer(value.type) && addressed->escapes_binding));
        return;
    }
    if (mutable && map_type(value.type) && !retain_local_record(value.type, addressed)) {
        VValue owner = has_runtime() && array_escapes(name.text) ? application_allocations(p, name.line) : p->array_scope;
        value = copy_array_value(p, value, owner, V_RECORD_SHARE);
        p->array_scope_used = true;
    } else if (array_type(value.type) && !value.slice_view && has_runtime() &&
               ((addressed && addressed->escapes_binding) ||
                (!array_of(value.type).length && array_escapes(name.text)))) {
        /* Retain the binding before its first use so workers and mapped
         * element references observe writes through the original array. */
        value = retain_local_array(p, value, name.line, true);
        p->locals[index].borrowed_array = !array_of(value.type).length;
        p->locals[index].stable_record = true;
    } else if (addressed && addressed->member_address && !addressed->direct && array_type(value.type) &&
               !array_of(value.type).length && has_runtime()) {
        /* Even an immutable empty array needs a writable descriptor for
         * unsafe header access. Keep the existing data pointer intact. */
        value = new_array_binding(p, value, application_allocations(p, name.line));
        p->locals[index].array_binding = true;
    } else if (addressed && addressed->explicit_address && (!addressed->field || addressed->direct) &&
               array_type(value.type) && !array_of(value.type).length && has_runtime()) {
        /* The header itself may escape. Give each binding its own address
         * and use its owner for subsequent growth and replacement. */
        value = retain_local_array(p, value, name.line, false);
        p->locals[index].borrowed_array = true;
    } else if (mutable && array_type(value.type) && !array_of(value.type).length) {
        VValue binding = stack_value(p, value.type, reserve_stack(p, V_ARRAY_HEADER, 8));
        store_array_binding(p, binding, value, p->array_scope);
        if (value.fresh_array) store_field(p, binding, &array_field_writer, binding);
        p->locals[index].array_binding = true;
        p->array_scope_used = true;
        value = binding;
    } else if (array_type(value.type)) {
        VArrayType array = array_of(value.type);
        if (array.length && addressed && (addressed->explicit_address || addressed->mutable_capture) && has_runtime()) {
            value = transfer_array_value(p, value, application_allocations(p, name.line));
            p->locals[index].stable_record = true;
        } else {
            value = array.length ? snapshot_fixed_array(p, value) : snapshot_array_value(p, value);
        }
        if (addressed && addressed->field && !array.length && !pointer_type(array.element))
            value = transfer_array_value(p, value, application_allocations(p, name.line));
    } else if (record_type(value.type)) {
        bool retain = retain_local_record(value.type, addressed) ||
                      (has_runtime() && borrows_array(value.type) && array_escapes(name.text));
        if (retain) value = retain_record_storage(p, value, name.line);
        else value = snapshot_record(p, value);
        p->locals[index].addressable_record = retain;
        p->locals[index].stable_record = retain;
    }
    if (byte_buffer_pointer(value.type) && has_runtime()) {
        p->locals[index].buffer_slot = typed_slot(p, VT_POINTER) + 1;
        write_buffer_storage(p, p->locals[index].buffer_slot, value);
    }
    if (!mutable && string_reference(value.type) && value.string_size) {
        p->locals[index].string_size = typed_slot(p, VT_INT) + 1;
        write_string_size(p, p->locals[index].string_size, value);
    }
    write_slot(p, index, value);
}

static void store_local(VParser *p, VToken name, bool mutable, VValue value) {
    bind_value(p, name, mutable, value, false);
}

static VValue literal(VParser *p, uint32_t offset) {
    return (VValue){.type = VT_STRING, .wire = emit(p, OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE,
                                                   WIRE_NONE, WIRE_NONE, (int32_t)offset)};
}

static uint32_t remember_binary_literal(uint32_t offset, uint32_t length, int at) {
    V_RESERVE(binary_literals, binary_literals.count + 1, at, "V: cannot record binary literal length");
    binary_literals.data[binary_literals.count++] = (VBinaryLiteral){offset, length};
    return offset;
}

static uint32_t store_v_bytes(CfStr bytes, int at) {
    uint32_t length;
    uint32_t offset = v_store_sized_string(bytes, at, &length);
    return length ? remember_binary_literal(offset, length, at) : offset;
}

static uint32_t store_v_literal(VToken text) {
    if (text.kind != V_STRING) return v_store_string(text);
    return store_v_bytes(cf_str(text.text.ptr + 1, text.text.len - 2), text.line);
}

static uint32_t binary_literal_size(uint32_t offset) {
    for (size_t i = 0; i < binary_literals.count; i++)
        if (binary_literals.data[i].offset == offset) return binary_literals.data[i].length;
    return 0;
}

static int literal_order(uint32_t a, uint32_t b) {
    const char *left = g_cf.str_pool + a, *right = g_cf.str_pool + b;
    uint32_t x = binary_literal_size(a), y = binary_literal_size(b);
    if (!x && !y) return strcmp(left, right);
    size_t n = x ? x : strlen(left), m = y ? y : strlen(right);
    int order = memcmp(left, right, n < m ? n : m);
    return order ? order : (n > m) - (n < m);
}

static VValue v_string_literal(VParser *p, uint32_t offset) {
    VValue value = literal(p, offset);
    uint32_t length = binary_literal_size(offset);
    if (length) value.string_size = constant(p, VT_INT, length).wire + 1;
    return value;
}

static VValue string_constant(VParser *p, const char *s) {
    if (!*s) {
        if (empty_string_offset == UINT32_MAX) empty_string_offset = cf_store_literal("", 1);
        return literal(p, empty_string_offset);
    }
    return literal(p, cf_store_literal(s, strlen(s) + 1));
}

static uint32_t vexeroot_literal(VParser *p, int at) {
    const char *root = v_library_root(p->program);
    if (!*root) cf_die(at, "V: cannot expand @VEXEROOT");
    return cf_store_literal(root, strlen(root) + 1);
}

static uint32_t vexe_literal(VParser *p, int at) {
    const char *root = v_library_root(p->program);
    if (!*root) cf_die(at, "V: cannot expand @VEXE");
    char path[PATH_MAX];
    size_t root_len = strlen(root);
    const char *sep = root_len && root[root_len - 1] != '/' ? "/" : "";
    int n = snprintf(path, sizeof(path), "%s%sv", root, sep);
    if (n < 0 || (size_t)n >= sizeof(path)) cf_die(at, "V: @VEXE path is too long");
    return cf_store_literal(path, (size_t)n + 1);
}

static uint32_t vmodroot_literal(VParser *p) {
    char root[PATH_MAX];
    v_module_root(p->program, p->file, root);
    return cf_store_literal(root, strlen(root) + 1);
}

static VValue int128_literal(VParser *p, VType type, __uint128_t bits);

static VValue scalar_value(VParser *p, VType type, VScalar initial) {
    if (callback_type(type) && initial.function)
        return (VValue){.type = type, .wire = emit(p, OP_CORE_ADDR, FLAG_PURE, 0,
                        WIRE_NONE, WIRE_NONE, WIRE_NONE, initial.function - 1)};
    if (int128_type(type)) return int128_literal(p, type, initial.wide);
    if (underlying(type) == VT_STRING) {
        VValue value = v_string_literal(p, initial.string);
        value.type = type;
        return value;
    }
    if (underlying(type) == VT_C_STRING) {
        VValue value = literal(p, initial.string);
        value.type = type;
        return value;
    }
    if (floating(type)) return float_constant(p, type, initial.real);
    return constant(p, type, initial.integer);
}

static size_t c_header_scope(const VProgram *program, uint16_t module, uint16_t files[V_MAX_FILES]) {
    bool seen[V_BUILTIN_NAMESPACE + 1] = {0};
    uint16_t modules[V_BUILTIN_NAMESPACE + 1] = {module};
    seen[module] = true;
    size_t module_count = 1, file_count = 0;
    for (size_t j = 0; j < module_count; j++) {
        for (uint16_t i = 0; i < program->file_count; i++) {
            const VFile *file = &program->files[i];
            if (file->module != modules[j]) continue;
            if (!v_is_test_file(file->path)) files[file_count++] = i;
            for (size_t k = 0; k < file->import_count; k++) {
                uint16_t dependency = file->imports[k].module;
                if (dependency > V_BUILTIN_NAMESPACE || seen[dependency]) continue;
                seen[dependency] = true;
                modules[module_count++] = dependency;
            }
        }
    }
    for (uint16_t i = 0; i < program->file_count; i++) {
        const VFile *file = &program->files[i];
        if (seen[file->module] && v_is_test_file(file->path)) files[file_count++] = i;
    }
    return file_count;
}

static VStaticValue c_numeric_constant(VParser *p, VToken name) {
#define V_C_INT(symbol) {CF_STR_INIT(#symbol), (int64_t)(symbol)}
    static const struct { CfStr name; int64_t value; } entries[] = {
        V_C_INT(EACCES), V_C_INT(EADDRNOTAVAIL), V_C_INT(EAFNOSUPPORT), V_C_INT(EAGAIN), V_C_INT(EBADF),
        V_C_INT(EEXIST), V_C_INT(EINPROGRESS), V_C_INT(EINTR), V_C_INT(EPROTONOSUPPORT),
        V_C_INT(EINVAL), V_C_INT(EIO), V_C_INT(ENOENT), V_C_INT(ENOMEM), V_C_INT(ENOSYS),
        V_C_INT(ENOTDIR), V_C_INT(EPERM), V_C_INT(EPIPE), V_C_INT(ETIMEDOUT), V_C_INT(EWOULDBLOCK),
        V_C_INT(STDIN_FILENO), V_C_INT(STDOUT_FILENO), V_C_INT(STDERR_FILENO),
        V_C_INT(SIGHUP), V_C_INT(SIGINT), V_C_INT(SIGKILL), V_C_INT(SIGPIPE), V_C_INT(SIGSTOP), V_C_INT(SIGTERM),
        V_C_INT(SIGTSTP), V_C_INT(SIGWINCH), V_C_INT(WNOHANG),
        V_C_INT(F_GETFL), V_C_INT(F_SETFL), V_C_INT(F_GETFD), V_C_INT(F_SETFD), V_C_INT(FD_CLOEXEC),
#ifdef FIONREAD
        V_C_INT(FIONREAD),
#endif
        V_C_INT(O_NONBLOCK),
        V_C_INT(O_RDONLY), V_C_INT(O_WRONLY), V_C_INT(O_RDWR), V_C_INT(O_CREAT),
        V_C_INT(O_EXCL), V_C_INT(O_NOCTTY), V_C_INT(O_TRUNC), V_C_INT(O_APPEND), V_C_INT(O_SYNC),
#ifdef O_NOFOLLOW
        V_C_INT(O_NOFOLLOW),
#endif
#ifdef O_CLOEXEC
        V_C_INT(O_CLOEXEC),
#endif
        V_C_INT(LOCK_SH), V_C_INT(LOCK_EX), V_C_INT(LOCK_NB), V_C_INT(LOCK_UN),
        V_C_INT(POLLIN), V_C_INT(POLLOUT), V_C_INT(POLLERR), V_C_INT(POLLHUP), V_C_INT(POLLNVAL),
        V_C_INT(CLOCK_REALTIME), V_C_INT(CLOCK_MONOTONIC),
        V_C_INT(SOCK_DGRAM), V_C_INT(SOCK_STREAM), V_C_INT(SOCK_SEQPACKET), V_C_INT(SOCK_RAW),
        V_C_INT(AF_UNIX), V_C_INT(AF_INET), V_C_INT(AF_INET6), V_C_INT(AF_UNSPEC),
        V_C_INT(IPPROTO_IP), V_C_INT(IPPROTO_ICMP), V_C_INT(IPPROTO_TCP), V_C_INT(IPPROTO_UDP), V_C_INT(IPPROTO_IPV6),
        V_C_INT(IPPROTO_RAW), V_C_INT(IPPROTO_ICMPV6), V_C_INT(IPV6_V6ONLY),
        V_C_INT(SO_BROADCAST), V_C_INT(SO_DEBUG), V_C_INT(SO_DONTROUTE), V_C_INT(SO_ERROR),
        V_C_INT(SO_KEEPALIVE), V_C_INT(SO_LINGER), V_C_INT(SO_OOBINLINE), V_C_INT(SO_REUSEADDR),
        V_C_INT(SO_RCVBUF), V_C_INT(SO_RCVLOWAT), V_C_INT(SO_RCVTIMEO), V_C_INT(SO_SNDBUF),
        V_C_INT(SO_SNDLOWAT), V_C_INT(SO_SNDTIMEO), V_C_INT(SO_TYPE), V_C_INT(SOL_SOCKET), V_C_INT(TCP_NODELAY),
#ifdef SO_NOSIGPIPE
        V_C_INT(SO_NOSIGPIPE),
#endif
#ifdef MSG_NOSIGNAL
        V_C_INT(MSG_NOSIGNAL),
#endif
#ifdef MSG_DONTWAIT
        V_C_INT(MSG_DONTWAIT),
#endif
        V_C_INT(_IOFBF), V_C_INT(_IOLBF), V_C_INT(_IONBF),
        V_C_INT(SEEK_SET), V_C_INT(SEEK_CUR), V_C_INT(SEEK_END),
#ifdef _SC_PAGESIZE
        V_C_INT(_SC_PAGESIZE),
#endif
        V_C_INT(BRKINT), V_C_INT(ICANON), V_C_INT(ICRNL), V_C_INT(INPCK), V_C_INT(ISTRIP),
        V_C_INT(IXON), V_C_INT(ECHO), V_C_INT(IEXTEN), V_C_INT(ISIG), V_C_INT(CS8),
        V_C_INT(VMIN), V_C_INT(VTIME), V_C_INT(TCSAFLUSH), V_C_INT(TCSANOW),
        V_C_INT(TCIFLUSH), V_C_INT(TCOFLUSH), V_C_INT(TIOCGWINSZ), V_C_INT(TIOCSWINSZ), V_C_INT(TIOCSCTTY),
    };
#undef V_C_INT
    if (g_cf.target_arch == HOST_ARCH && !strcmp(v_target_platform(), v_host_platform())) {
        /* C signal handler sentinels are function pointers, not integer macros. */
        if (cf_str_eq(name.text, CF_STR_LIT("SIG_ERR")))
            return (VStaticValue){.type = VT_POINTER, .value.integer = (intptr_t)SIG_ERR};
        if (cf_str_eq(name.text, CF_STR_LIT("SIG_DFL")))
            return (VStaticValue){.type = VT_POINTER, .value.integer = (intptr_t)SIG_DFL};
        if (cf_str_eq(name.text, CF_STR_LIT("SIG_IGN")))
            return (VStaticValue){.type = VT_POINTER, .value.integer = (intptr_t)SIG_IGN};
        if (cf_str_eq(name.text, CF_STR_LIT("FLT_EPSILON")))
            return (VStaticValue){.type = VT_F32, .value.real = FLT_EPSILON};
        if (cf_str_eq(name.text, CF_STR_LIT("DBL_EPSILON")))
            return (VStaticValue){.type = VT_F64, .value.real = DBL_EPSILON};
        for (size_t i = 0; i < sizeof(entries) / sizeof(*entries); i++) {
            if (!cf_str_eq(name.text, entries[i].name)) continue;
            int64_t value = entries[i].value;
            VType type = value < INT32_MIN || value > INT32_MAX ? VT_USIZE : VT_INT;
            return (VStaticValue){.type = type, .value.integer = value};
        }
        if (p->scanning_static) return (VStaticValue){0};
        uint16_t module = current_module(p);
        for (size_t i = 0; i < c_integer_constants.count; i++) {
            const VCIntegerConstant *cached = &c_integer_constants.data[i];
            if (cached->module == module && cf_str_eq(cached->name, name.text)) return cached->value;
        }
        uint16_t files[V_MAX_FILES];
        size_t count = c_header_scope(p->program, module, files);
        uint64_t bits;
        bool is_unsigned;
        if (v_probe_c_integer(files, count, name.text, &bits, &is_unsigned)) {
            int64_t integer = (int64_t)bits;
            VType type = VT_INT;
            if (is_unsigned && bits > INT32_MAX) type = bits <= UINT32_MAX ? VT_U32 : VT_USIZE;
            if (!is_unsigned && (integer < INT32_MIN || integer > INT32_MAX)) type = VT_I64;
            VStaticValue value = {.type = type, .value.integer = integer};
            VCIntegerConstant *data = V_RESERVE(c_integer_constants, c_integer_constants.count + 1, name.line, "V: cannot collect C integer constants");
            data[c_integer_constants.count++] = (VCIntegerConstant){name.text, module, value};
            return value;
        }
    }
    if (p->scanning_static) return (VStaticValue){0};
    cf_die(name.line, "V: unknown C integer constant '%.*s' for this target", CF_STR_FMT(name.text));
}

static void save_constant(VConstant value, int at) {
    VConstant *data = V_RESERVE(constants, constants.count + 1, at, "V: cannot allocate constants");
    data[constants.count++] = value;
}

static void register_builtin_constants(void) {
#define V_LIMIT(label, value_type, bits) { .name = CF_STR_INIT(#label), .type = value_type, \
                                         .value.integer = bits, .module = V_BUILTIN_NAMESPACE, .public = true }
    const VConstant limits[] = {
        V_LIMIT(error_sentinel, VT_ERROR, 0),
        V_LIMIT(min_i8, VT_I8, INT8_MIN), V_LIMIT(max_i8, VT_I8, INT8_MAX),
        V_LIMIT(min_i16, VT_I16, INT16_MIN), V_LIMIT(max_i16, VT_I16, INT16_MAX),
        V_LIMIT(min_i32, VT_I32, INT32_MIN), V_LIMIT(max_i32, VT_I32, INT32_MAX),
        V_LIMIT(min_i64, VT_I64, INT64_MIN), V_LIMIT(max_i64, VT_I64, INT64_MAX),
        V_LIMIT(min_int, VT_INT, cf_target_ilp32() ? INT32_MIN : INT64_MIN),
        V_LIMIT(max_int, VT_INT, cf_target_ilp32() ? INT32_MAX : INT64_MAX),
        V_LIMIT(min_u8, VT_BYTE, 0), V_LIMIT(max_u8, VT_BYTE, UINT8_MAX),
        V_LIMIT(min_u16, VT_U16, 0), V_LIMIT(max_u16, VT_U16, UINT16_MAX),
        V_LIMIT(min_u32, VT_U32, 0), V_LIMIT(max_u32, VT_U32, UINT32_MAX),
        V_LIMIT(min_u64, VT_USIZE, 0), V_LIMIT(max_u64, VT_USIZE, -1),
    };
#undef V_LIMIT
    for (size_t i = 0; i < sizeof(limits) / sizeof(*limits); i++) save_constant(limits[i], 0);
}

static const VConstant *find_constant(uint16_t module, CfStr name) {
    for (size_t i = 0; i < constants.count; i++) {
        const VConstant *value = &constants.data[i];
        if (value->module == module && cf_str_eq(value->name, name)) return value;
    }
    return NULL;
}

static const VConstant *accessible_constant(VParser *p, int module, VToken name) {
    if (module < 0) return NULL;
    const VConstant *value = find_constant((uint16_t)module, name.text);
    if (value && module != current_module(p) && !value->public)
        cf_die(name.line, "V: constant '%.*s' is private", CF_STR_FMT(name.text));
    return value;
}

static const VConstant *register_vlib_constant(VParser *p, VToken name, bool local);

static const VConstant *unqualified_constant(VParser *p, VToken name, int imported) {
    const VConstant *value = find_constant(current_module(p), name.text);
    if (!value) value = accessible_constant(p, imported, name);
    if (value) return value;
    bool local = current_module(p) == V_BUILTIN_NAMESPACE;
    value = find_constant(V_BUILTIN_NAMESPACE, name.text);
    if (value) return value->public || local ? value : NULL;
    return p->load_builtin_declarations ? register_vlib_constant(p, name, local) : NULL;
}

static int find_qualified_function(const VParser *p, uint16_t module, CfStr name, VType receiver, CfStr owner) {
    for (uint16_t link = function_heads[cf_str_hash(name) % MAX_CORES]; link; link = function_next[link - 1]) {
        uint32_t i = link - 1;
        if (functions[i].receiver == receiver &&
            p->program->files[functions[i].file].module == module &&
            cf_str_eq(owner, functions[i].owner) &&
            cf_str_eq(name, functions[i].name))
            return (int)i;
    }
    return -1;
}

static int find_function(const VParser *p, uint16_t module, CfStr name, VType receiver) {
    return find_qualified_function(p, module, name, receiver, (CfStr){0});
}

static VValue call(VParser *p, uint8_t code, int id, VType result,
                   const VValue *args, uint8_t count, uint8_t fixed) {
    uint8_t gp = 0, fp = 0;
    for (uint8_t i = 0; i < count; i++) {
        uint8_t index = floating(args[i].type) ? fp++ : gp++;
        CType abi = code == OP_EXTERN_CALL && i < fixed ? c_scalar_abi_type(args[i].type) : abi_type(args[i].type);
        uint16_t arg = emit(p, OP_ARG, flags(args[i].type), index, args[i].wire, WIRE_NONE, WIRE_NONE,
                            (int32_t)cf_type_size(abi));
        g_cf.nodes[arg].next = i < fixed ? UINT16_MAX : i - fixed;
    }
    uint8_t result_flags = (code == OP_EXTERN_CALL || code == OP_CALL_IND) && underlying(result) == VT_BOOL
        ? 0 : flags(result);
    uint16_t target = code == OP_CALL_IND ? (uint16_t)id : WIRE_NONE;
    if (code == OP_CALL_IND)
        id = result == VT_VOID ? 0 : result_flags & FLAG_F32 ? 3 : result_flags & FLAG_FLOAT ? 2 : 1;
    uint16_t wire = emit(p, code, result_flags, count, target, WIRE_NONE, WIRE_NONE, id);
    g_cf.nodes[wire].next = count - fixed;
    p->core->has_calls = true;
    if (code == OP_EXTERN_CALL && underlying(result) == VT_INT)
        return (VValue){.type = result, .wire = op(p, OP_SXTW, wire, WIRE_NONE)};
    return normalize_register(p, (VValue){.type = result, .wire = wire});
}

static VValue program_arguments(VParser *p);
static VValue lower_static_value(VParser *p, VStaticValue value);
static bool type_application_followed_by(VLexer lex, int suffix);
static void initialize_fields(VParser *p, const VRecord *record, VValue value, size_t initialized);

static bool runtime_constant(const VConstant *value) {
    return value->initializer.kind || value->expression.token.kind;
}
static VType infer_constant_type(VParser *p, VConstant *value);

static VValue constant_array_data(VParser *p, const VConstant *value, int at);

static VValue error_sentinel(VParser *p);

static VValue constant_value(VParser *p, const VConstant *value) {
    if (value->aliased_constant) value = &constants.data[value->aliased_constant - 1];
    if (value->process_arguments) return program_arguments(p);
    if (value->type == VT_ERROR && value->module == V_BUILTIN_NAMESPACE &&
        cf_str_eq(value->name, CF_STR_LIT("error_sentinel"))) return error_sentinel(p);
    if (array_type(value->type) && !runtime_constant(value) && kind(p) == '.') {
        VLexer after = p->lex;
        v_advance(&after);
        if (cf_str_eq(after.token.text, CF_STR_LIT("len"))) {
            v_advance(&after);
            if (after.token.kind != '(' && !type_application_followed_by(after, '(')) {
                p->lex = after;
                return constant(p, VT_INT, value->array_count);
            }
        }
    }
    if (runtime_constant(value)) {
        VValue result = call(p, OP_CORE_CALL, value->getter, value->type, NULL, 0, 0);
        if (p->depth == p->pointer_argument_depth && p->expected_record_reference &&
            underlying(result.type) == p->expected_record_reference) {
            result.addressable_record = true;
            result.stable_record = true;
            return result;
        }
        if (borrows_array(result.type)) {
            p->array_scope_used = true;
            result = transfer_array_value(p, result, p->array_scope);
        }
        return result;
    }
    if (array_type(value->type) || map_type(value->type))
        return lower_static_value(p, (VStaticValue){.type = value->type, .first = value->array_first,
                                                  .count = value->array_count, .repeated = value->array_repeated});
    VValue result = scalar_value(p, value->type, value->value);
    result.untyped_float = value->untyped_float;
    result.untyped_integer = value->untyped_integer;
    return result;
}

static bool same_abi_type(CType a, CType b) {
    if (a.base != b.base || a.ptr_depth != b.ptr_depth) return false;
    if (a.fn_sig == b.fn_sig) return true;
    if (!a.fn_sig || !b.fn_sig) return false;
    FnSig left = g_cf.fn_sigs[a.fn_sig - 1], right = g_cf.fn_sigs[b.fn_sig - 1];
    if (left.num_params != right.num_params || left.is_variadic != right.is_variadic ||
        !same_abi_type(left.ret_type, right.ret_type)) return false;
    for (uint8_t i = 0; i < left.num_params; i++)
        if (!same_abi_type(g_cf.param_types[left.param_offset + i], g_cf.param_types[right.param_offset + i]))
            return false;
    return true;
}

/* Direct V declarations bypass the Darwin headers. On Intel the unsuffixed
 * functions use legacy struct stat and dirent layouts, whereas the host
 * layout probes use the SDK's default 64-bit inode ABI. */
static CfStr darwin_x64_libc_name(CfStr name) {
#define V_INODE64(symbol) {CF_STR_INIT(#symbol), CF_STR_INIT(#symbol "$INODE64")}
    static const struct { CfStr name, symbol; } aliases[] = {
        V_INODE64(stat), V_INODE64(lstat), V_INODE64(fstat), V_INODE64(fstatat),
        V_INODE64(statfs), V_INODE64(fstatfs), V_INODE64(opendir), V_INODE64(fdopendir),
        V_INODE64(readdir), V_INODE64(readdir_r), V_INODE64(rewinddir),
        V_INODE64(seekdir), V_INODE64(telldir), V_INODE64(scandir), V_INODE64(alphasort),
        {CF_STR_INIT("realpath"), CF_STR_INIT("realpath$DARWIN_EXTSN")},
    };
#undef V_INODE64
    for (size_t i = 0; i < sizeof(aliases) / sizeof(*aliases); i++)
        if (cf_str_eq(name, aliases[i].name)) return aliases[i].symbol;
    return name;
}

static uint16_t declare_external(VParser *p, CfStr name, VType result,
                                 const VType *params, uint8_t count, bool variadic) {
    if (cf_target_dos32() && !cf_str_eq(name, CF_STR_LIT("puts")) &&
        !cf_str_eq(name, CF_STR_LIT("putchar")))
        cf_die(line(p), "V: i386-dos has no hosted runtime for '%.*s'. "
                        "Use runtime-free code and println with a string",
               CF_STR_FMT(name));
    if (cf_target_darwin() && g_cf.target_arch == ARCH_X64) name = darwin_x64_libc_name(name);
    uint32_t id = 0;
    while (id < g_cf.extern_count && !cf_str_eq(name, cf_str_cstr(g_cf.externs[id].name))) id++;
    int at = line(p);
    CType return_type = foreign_abi_type(result, at);
    CType param_types[MAX_CALL_ARGS];
    for (uint8_t i = 0; i < count; i++) param_types[i] = foreign_abi_type(params[i], at);
    if (id == g_cf.extern_count) {
        if (id >= MAX_EXTERNS) cf_die(line(p), "V: too many external functions");
        uint32_t param = cf_reserve_param_types(count);
        if (count) memcpy(g_cf.param_types + param, param_types, count * sizeof(*param_types));
        g_cf.externs[id] = (ExternFn){.ret_type = return_type, .num_params = count,
                                      .param_offset = param, .is_variadic = variadic};
        cf_str_terminate(g_cf.externs[id].name, name);
        g_cf.extern_count++;
    } else {
        const ExternFn *existing = &g_cf.externs[id];
        bool matches = same_abi_type(existing->ret_type, return_type) &&
                       existing->num_params == count && existing->is_variadic == variadic;
        for (uint8_t i = 0; matches && i < count; i++)
            matches = same_abi_type(g_cf.param_types[existing->param_offset + i], param_types[i]);
        if (!matches) cf_die(line(p), "V: conflicting C ABI signatures for '%.*s'", CF_STR_FMT(name));
    }
    return (uint16_t)id;
}

static VValue native_call(VParser *p, const char *name, VType result,
                          const VValue *args, uint8_t count, uint8_t fixed) {
    VType params[MAX_CALL_ARGS];
    for (uint8_t i = 0; i < fixed; i++) params[i] = args[i].type;
    uint16_t id = declare_external(p, cf_str_cstr(name), result, fixed ? params : NULL, fixed, fixed != count);
    return call(p, OP_EXTERN_CALL, id, result, args, count, fixed);
}

static VForeign *find_foreign(CfStr name) {
    for (unsigned i = 0; i < foreign_count; i++)
        if (cf_str_eq(name, foreign_functions[i].name)) return &foreign_functions[i];
    return NULL;
}

static const VForeign *register_libc_variable(VParser *p, VToken name);

static VValue foreign_variable_address(VParser *p, const VForeign *variable) {
    return call(p, OP_EXTERN_CALL, variable->id, VT_POINTER, NULL, 0, 0);
}

static void save_foreign(VParser *p, VForeign signature, const VType *params);
static VForeign *register_vlib_foreign(VParser *p, VToken symbol);

static VForeign *resolve_foreign_call(VParser *p, VToken symbol) {
    VForeign *function = find_foreign(symbol.text);
    if (function) return function;
    /* V exposes this libc declaration through its implicit builtin module. */
    if (cf_str_eq(symbol.text, CF_STR_LIT("memset"))) {
        const VType params[] = {VT_POINTER, VT_INT, VT_USIZE};
        save_foreign(p, (VForeign){.name = symbol.text, .line = symbol.line, .count = 3,
                                   .result = VT_POINTER, .c_extern = true}, params);
        return find_foreign(symbol.text);
    }
    return register_vlib_foreign(p, symbol);
}

static uint16_t float_compare(VParser *p, uint8_t cc, VValue a, VValue b) {
    if (cc == CC_LT || cc == CC_LE) {
        VValue swap = a;
        a = b;
        b = swap;
        cc = cc == CC_LT ? CC_GT : CC_GE;
    }
    uint8_t cmp_flags = FLAG_PURE | FLAG_BOOL | (flags(a.type) & FLAG_F32);
    if (cc == CC_EQ || cc == CC_NE) {
        /* GE is ordered on both backends. Test both directions for equality. */
        uint16_t le = emit(p, OP_FCMP, cmp_flags, CC_GE, b.wire, a.wire, WIRE_NONE, 0);
        uint16_t ge = emit(p, OP_FCMP, cmp_flags, CC_GE, a.wire, b.wire, WIRE_NONE, 0);
        uint16_t equal = op(p, OP_AND, le, ge);
        return cc == CC_EQ ? equal : op(p, OP_LNOT, equal, WIRE_NONE);
    }
    return emit(p, OP_FCMP, cmp_flags, cc, a.wire, b.wire, WIRE_NONE, 0);
}

static VValue collection_length(VParser *p, VValue value, int at);

static VValue compare(VParser *p, uint8_t cc, VValue a, VValue b) {
    a.type = underlying(a.type);
    b.type = underlying(b.type);
    if (floating(a.type)) return (VValue){.type = VT_BOOL, .wire = float_compare(p, cc, a, b)};
    if (a.type == VT_STRING) {
        if (a.string_size || b.string_size) {
            VValue left = collection_length(p, a, line(p)), right = collection_length(p, b, line(p));
            uint16_t shorter = compare(p, CC_LT, left, right).wire;
            VValue count = {.type = VT_USIZE, .wire = emit(p, OP_MUX, FLAG_PURE, 0,
                                                         left.wire, right.wire, shorter, 0)};
            a.type = b.type = VT_POINTER;
            VValue args[] = {a, b, count};
            VValue order = native_call(p, "memcmp", VT_INT, args, 3, 3);
            VValue equal = compare(p, CC_EQ, order, constant(p, VT_INT, 0));
            uint16_t difference = op(p, OP_SUB, left.wire, right.wire);
            a = (VValue){.type = VT_INT, .wire = emit(p, OP_MUX, FLAG_PURE, 0,
                                                     difference, order.wire, equal.wire, 0)};
        } else {
            VValue args[] = {a, b};
            a = native_call(p, "strcmp", VT_INT, args, 2, 2);
        }
        b = constant(p, VT_INT, 0);
    }
    if (a.type == VT_USIZE) {
        switch (cc) {
        case CC_LT: cc = CC_LO; break;
        case CC_LE: cc = CC_LS; break;
        case CC_GT: cc = CC_HI; break;
        case CC_GE: cc = CC_HS; break;
        }
    }
    return (VValue){.type = VT_BOOL, .wire = emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, cc, a.wire,
                                                 b.wire, WIRE_NONE, 0)};
}

static VValue compare_integers(VParser *p, uint8_t cc, VValue a, VValue b) {
    /* A rune gives an integer literal its 32-bit unsigned representation. */
    if (rune_integer_pair(a.type, b.type)) {
        VValue *integer = unsigned_word(a.type) ? &b : &a;
        const Node *value = &g_cf.nodes[integer->wire];
        if (integer->type == VT_INT && integer->untyped_integer && value->op == OP_CONST)
            *integer = constant(p, VT_U32, (uint32_t)g_cf.consts[value->imm]);
    }
    if (a.type != VT_USIZE && b.type != VT_USIZE) return compare(p, cc, a, b);

    bool unsigned_left = a.type == VT_USIZE;
    VValue other = unsigned_left ? b : a;
    a.type = VT_USIZE;
    VValue result = compare(p, cc, a, b);
    if (unsigned_integer(other.type)) return result;
    const Node *value = &g_cf.nodes[other.wire];
    if (value->op == OP_CONST && g_cf.consts[value->imm] >= 0) return result;

    /* A negative operand sorts below every unsigned value, even when its bits match. */
    bool matches_negative = cc == CC_NE || (unsigned_left ? cc == CC_GT || cc == CC_GE
                                                         : cc == CC_LT || cc == CC_LE);
    VValue sign = compare(p, matches_negative ? CC_LT : CC_GE, other, constant(p, other.type, 0));
    result.wire = op(p, matches_negative ? OP_OR : OP_AND, result.wire, sign.wire);
    return result;
}

static VValue int_op(VParser *p, uint8_t code, VValue a, VValue b) {
    if (a.type == VT_USIZE || unsigned_word(a.type)) {
        if (code == OP_SDIV) code = OP_UDIV;
        if (code == OP_SMOD) code = OP_UMOD;
        if (code == OP_ASR) code = OP_LSR;
        VValue result = {.type = a.type, .wire = op(p, code, a.wire, b.wire)};
        return a.type != VT_USIZE ? normalize_register(p, result) : result;
    }
    if (integer_width(a.type) == 64) return (VValue){.type = a.type, .wire = op(p, code, a.wire, b.wire)};
    uint16_t input = code == OP_LSR ? op(p, OP_UXTW, a.wire, WIRE_NONE) : a.wire;
    uint16_t result = op(p, code, input, b.wire);
    return (VValue){.type = a.type == VT_I32 ? VT_I32 : VT_INT, .wire = op(p, OP_SXTW, result, WIRE_NONE)};
}

/* Combine two adjacent stars only in operator position. In a prefix
 * expression the same tokens can dereference two pointer levels. */
static int infix_kind(const VLexer *lex) {
    return lex->token.kind == '*' && *lex->next == '*' ? V_POWER : lex->token.kind;
}

static VToken read_infix(VLexer *lex) {
    VToken token = lex->token;
    token.kind = infix_kind(lex);
    if (token.kind == V_POWER) {
        token.text.len = 2;
        v_advance(lex);
    }
    v_advance(lex);
    return token;
}

static int precedence(int k);

static int rhs_precedence(int kind) {
    int prec = precedence(kind);
    return kind == V_POWER ? prec : prec + 1;
}

/* These operators expand to native operations before IR emission. */
enum { V_OP_LOGICAL_AND = UINT8_MAX - 2, V_OP_LOGICAL_OR, V_OP_POWER };

static uint8_t arith_op(int k) {
    switch (k) {
    case '+': case V_ADD_ASSIGN: case V_INC: return OP_ADD;
    case '-': case V_SUB_ASSIGN: case V_DEC: return OP_SUB;
    case '*': case V_MUL_ASSIGN: return OP_MUL;
    case V_POWER: case V_POWER_ASSIGN: return V_OP_POWER;
    case V_LOGICAL_AND_ASSIGN: return V_OP_LOGICAL_AND;
    case V_LOGICAL_OR_ASSIGN: return V_OP_LOGICAL_OR;
    case '/': case V_DIV_ASSIGN: return OP_SDIV;
    case '%': case V_MOD_ASSIGN: return OP_SMOD;
    case '&': case V_AND_ASSIGN: return OP_AND;
    case '|': case V_OR_ASSIGN: return OP_OR;
    case '^': case V_XOR_ASSIGN: return OP_XOR;
    case V_SHL: case V_SHL_ASSIGN: return OP_SHL;
    case V_SHR: case V_SHR_ASSIGN: return OP_ASR;
    case V_USHR: case V_USHR_ASSIGN: return OP_LSR;
    default: return 0;
    }
}

static bool flag_bit_operation(uint8_t operation) {
    return operation == OP_AND || operation == OP_OR || operation == OP_XOR;
}

static VType scalar_pointer_target(VType type) {
    if (underlying(type) == VT_C_STRING) return CHAR_MIN < 0 ? VT_I8 : VT_BYTE;
    if (!pointer_type(type)) return VT_VOID;
    VType pointee = pointer_types.data[underlying(type) - VT_POINTER_BASE].pointee;
    VType target = underlying(pointee);
    return target && (c_abi_scalar(target) || c_pointer(target)) ? pointee : VT_VOID;
}

static VType indexed_pointer_target(VType type) {
    VType scalar = scalar_pointer_target(type);
    if (scalar) return scalar;
    VType target = single_pointer_target(type);
    return callback_type(target) || (record_type(target) && !map_type(target)) ? target : VT_VOID;
}

static VValue offset_scalar_pointer(VParser *p, VValue pointer, VValue offset, uint8_t arithmetic, int at) {
    const char *name = byte_pointer(pointer.type) ? "byte pointer" : "scalar pointer";
    if (!p->unsafe) cf_die(at, "V: %s arithmetic requires unsafe", name);
    if (arithmetic != OP_ADD && arithmetic != OP_SUB)
        cf_die(at, "V: %s arithmetic requires addition or subtraction", name);
    if (!integer_width(underlying(offset.type)))
        cf_die(at, "V: %s offset must be an integer", name);
    uint32_t stride = element_stride(indexed_pointer_target(pointer.type));
    if (stride != 1) offset.wire = op(p, OP_MUL, offset.wire, constant(p, VT_USIZE, stride).wire);
    return (VValue){.type = pointer.type, .wire = op(p, arithmetic, pointer.wire, offset.wire)};
}

static VValue pointer_distance(VParser *p, VValue lhs, VValue rhs, int at) {
    if (!p->unsafe) cf_die(at, "V: pointer subtraction requires unsafe");
    VType target = indexed_pointer_target(lhs.type);
    if (target != indexed_pointer_target(rhs.type))
        cf_die(at, "V: pointer subtraction requires matching element types");
    uint32_t stride = element_stride(target);
    if (!stride) cf_die(at, "V: cannot subtract pointers to zero-sized elements");
    uint16_t distance = op(p, OP_SUB, lhs.wire, rhs.wire);
    if (stride != 1) distance = op(p, OP_SDIV, distance, constant(p, VT_INT, stride).wire);
    return (VValue){.type = VT_INT, .wire = distance};
}

typedef struct {
    VType type;
    bool constant;
    int64_t integer;
} VNumericOperand;

static VType common_numeric_type(VNumericOperand a, VNumericOperand b) {
    if (a.type == VT_F64 && !(b.type == VT_F32 && a.constant)) return VT_F64;
    if (b.type == VT_F64 && !(a.type == VT_F32 && b.constant)) return VT_F64;
    if (a.type == VT_F32 || b.type == VT_F32) return VT_F32;
    if (a.type == VT_I64 || b.type == VT_I64) return VT_I64;
    if (a.type == VT_USIZE || b.type == VT_USIZE) {
        if (b.type == VT_USIZE && integer_width(a.type) && !unsigned_integer(a.type) &&
            !(a.type == VT_INT && a.constant && a.integer >= 0)) return a.type;
        return VT_USIZE;
    }
    if (a.type == VT_U32 || b.type == VT_U32) return VT_U32;
    if (a.type == VT_RUNE || b.type == VT_RUNE) return VT_RUNE;
    if (a.type == VT_I32 || b.type == VT_I32) return VT_I32;
    if (a.type == b.type && narrow_integer(a.type)) return a.type;
    if (narrow_integer(b.type)) {
        VNumericOperand swap = a;
        a = b;
        b = swap;
    }
    if (narrow_integer(a.type) && b.type == VT_INT && b.constant &&
        fits_narrow_integer(a.type, b.integer, false)) return a.type;
    return VT_INT;
}

static VNumericOperand numeric_operand(VValue value) {
    if (value.wire == WIRE_NONE) return (VNumericOperand){.type = value.type};
    const Node *node = &g_cf.nodes[value.wire];
    bool immediate = node->op == OP_CONST;
    if (value.type == VT_F64) immediate &= value.untyped_float;
    if (value.type == VT_INT) immediate &= value.untyped_integer;
    return (VNumericOperand){value.type, immediate,
                            immediate && value.type == VT_INT ? g_cf.consts[node->imm] : 0};
}

static VType numeric_width(VValue a, VValue b) {
    return common_numeric_type(numeric_operand(a), numeric_operand(b));
}

static VStaticValue untyped_float_operand(VValue value) {
    if (value.wire == WIRE_NONE) return (VStaticValue){0};
    const Node *node = &g_cf.nodes[value.wire];
    if (node->op != OP_CONST) return (VStaticValue){0};
    int64_t bits = g_cf.consts[node->imm];
    if (value.type == VT_INT) return (VStaticValue){.type = VT_INT, .value.integer = bits};
    if (!value.untyped_float) return (VStaticValue){0};
    VStaticValue result = {.type = VT_F64, .untyped_float = true};
    memcpy(&result.value.real, &bits, sizeof(bits));
    return result;
}

static VValue float_op(VParser *p, uint8_t code, VValue a, uint16_t b) {
    return (VValue){.type = a.type, .wire = emit(p, code, FLAG_PURE | flags(a.type), 0,
                                                a.wire, b, WIRE_NONE, 0)};
}

static VValue shift_integer(VParser *p, uint8_t code, VValue a, VValue b, int at) {
    /* V uses u32 for >>> on a bare integer literal, even with 64-bit int. */
    if (code == OP_LSR && a.type == VT_INT && a.numeric_literal) a.type = VT_U32;
    unsigned width = integer_width(a.type);
    if (!width || !integer_width(b.type)) cf_die(at, "V: shift requires integer operands");
    if (code == OP_LSR || (code == OP_ASR && unsigned_integer(a.type))) {
        code = OP_LSR;
        a.type = unsigned_integer_type(a.type);
        a = normalize_register(p, a);
    }
    const Node *count = &g_cf.nodes[b.wire];
    bool immediate = count->op == OP_CONST;
    if (immediate && (uint64_t)g_cf.consts[count->imm] >= width) return constant(p, a.type, 0);
    VValue result = normalize_register(p, (VValue){.type = a.type, .wire = op(p, code, a.wire, b.wire)});
    if (immediate) return result;

    /* A negative count is also out of range when compared as an unsigned word. */
    b.type = VT_USIZE;
    VValue fits = compare(p, CC_LT, b, constant(p, VT_USIZE, width));
    VValue zero = constant(p, a.type, 0);
    result.wire = emit(p, OP_MUX, FLAG_PURE, 0, result.wire, zero.wire, fits.wire, 0);
    return result;
}

#include "int128_lowering.inc"

static VValue integer_power(VParser *p, VValue base, VValue exponent) {
    VType type = base.type;
    VValue one = constant(p, type, 1), zero = constant(p, type, 0);
    uint16_t result = typed_slot(p, type), power = typed_slot(p, type), remaining = typed_slot(p, VT_I64);
    uint32_t loop = label(p), done = label(p);
    write_slot(p, result, one);
    write_slot(p, power, base);
    exponent.type = VT_I64;
    write_slot(p, remaining, exponent);
    branch(p, OP_BRNZ, compare(p, CC_GE, exponent, constant(p, VT_I64, 0)).wire, loop);

    /* Integer reciprocals truncate to zero except at ±1. V uses -1 for
     * zero raised to a negative exponent. */
    branch(p, OP_BRNZ, compare(p, CC_EQ, base, one).wire, done);
    if (!unsigned_integer(type)) {
        uint32_t other = label(p);
        branch(p, OP_BRNZ, compare(p, CC_NE, base, constant(p, type, -1)).wire, other);
        branch(p, OP_BRZ, op(p, OP_AND, exponent.wire, one.wire), done);
        write_slot(p, result, base);
        jump(p, done);
        mark(p, other);
    }
    VValue negative = compare(p, CC_EQ, base, zero);
    negative.wire = op(p, OP_NEG, negative.wire, WIRE_NONE);
    write_slot(p, result, negative);
    jump(p, done);

    mark(p, loop);
    VValue n = read_slot(p, VT_I64, remaining);
    branch(p, OP_BRZ, n.wire, done);
    VValue factor = read_slot(p, type, power);
    VValue product = read_slot(p, type, result);
    uint16_t odd = op(p, OP_AND, n.wire, one.wire);
    uint16_t next = op(p, OP_MUL, product.wire, factor.wire);
    product.wire = emit(p, OP_MUX, FLAG_PURE, 0, next, product.wire, odd, 0);
    write_slot(p, result, product);
    write_slot(p, power, int_op(p, OP_MUL, factor, factor));
    write_slot(p, remaining, int_op(p, OP_LSR, n, one));
    jump(p, loop);
    mark(p, done);
    return normalize_register(p, read_slot(p, type, result));
}

static VValue numeric_op(VParser *p, uint8_t code, VValue a, VValue b, int at) {
    if (a.type == array_flags_type) {
        if (code != OP_AND && code != OP_OR && code != OP_XOR)
            cf_die(at, "V: array flags support only bitwise operations");
        return (VValue){.type = a.type, .wire = op(p, code, a.wire, b.wire)};
    }
    if (code == V_OP_POWER) {
        if (integer_width(a.type)) return integer_power(p, a, b);
        return native_call(p, a.type == VT_F32 ? "powf" : "pow", a.type, (VValue[]){a, b}, 2, 2);
    }
    if (code == OP_SHL || code == OP_ASR || code == OP_LSR) return shift_integer(p, code, a, b, at);
    if (!floating(a.type)) {
        VValue result = int_op(p, code, a, b);
        if (narrow_integer(a.type)) {
            result.type = a.type;
            return normalize_register(p, result);
        }
        return result;
    }
    switch (code) {
    case OP_ADD: code = OP_FADD; break;
    case OP_SUB: code = OP_FSUB; break;
    case OP_MUL: code = OP_FMUL; break;
    case OP_SDIV: code = OP_FDIV; break;
    default: cf_die(at, "V: unsupported floating-point operator");
    }
    return float_op(p, code, a, b.wire);
}

static int precedence(int k) {
    switch (k) {
    case V_ARROW: case V_OR: return 1;
    case V_AND: return 2;
    case V_EQ: case V_NE: case '<': case '>': case V_LE: case V_GE:
    case V_IN: case V_NOT_IN: case V_IS: case V_NOT_IS: return 3;
    case '+': case '-': case '|': case '^': return 4;
    case '*': case '/': case '%': case V_SHL: case V_SHR: case V_USHR: case '&': return 5;
    case V_POWER: return 6;
    default: return 0;
    }
}

static uint8_t comparison(int k) {
    switch (k) {
    case V_EQ: return CC_EQ;
    case V_NE: return CC_NE;
    case '<': return CC_LT;
    case '>': return CC_GT;
    case V_LE: return CC_LE;
    default: return CC_GE;
    }
}

static VValue expression(VParser *p, int min_prec);
static VNumericOperand inference_expression(VParser *p, VLexer *argument, int min_prec, unsigned depth);
static VType tuple_tag(VParser *p, const VType *items, uint8_t count, int at);
static VValue map_literal(VParser *p, VType expected);
static VValue empty_array(VParser *p, VType type);
static bool type_starts(int k);
static bool fixed_array_type_followed_by(VLexer lex, int delimiter);
static VValue array_literal(VParser *p, VType expected);

static bool ends_expression(int next) {
    return next != '.' && next != '[' && next != '#' && next != '(' && next != '?' && next != '!' &&
           next != V_AS && next != V_OR_BLOCK && !precedence(next);
}

static VValue parse_function_literal(VParser *p, int at, VType expected);

/* Count leading brackets only when the innermost literal is untyped []. */
static unsigned empty_array_depth(VLexer lex) {
    unsigned depth = 0;
    while (lex.token.kind == '[') {
        v_advance(&lex);
        depth++;
    }
    if (!depth || lex.token.kind != ']') return 0;
    v_advance(&lex);
    return lex.token.kind == ']' || lex.token.kind == ',' ? depth : 0;
}

/* Only adjacent brackets, ampersands and pointee form []&&T. */
static bool array_logical_and(VLexer lex, const char *end) {
    if (lex.token.kind != V_AND) return false;
    if (lex.token.text.ptr != end) return true;
    const char *target = lex.next;
    v_advance(&lex);
    return lex.token.text.ptr != target;
}

static bool take_empty_array(VParser *p) {
    if (kind(p) != '[' || peek(p) != ']') return false;
    VLexer after = p->lex;
    v_advance(&after);
    int at = after.token.line;
    const char *end = after.next;
    v_advance(&after);
    if (after.token.line == at && type_starts(after.token.kind) && !array_logical_and(after, end)) return false;
    p->lex = after;
    return true;
}

static VType expected_expression_type(const VParser *p) {
    return p->expected_branch_depth == p->depth ? p->expected_branch : VT_VOID;
}

static VValue typed_expression(VParser *p, int min_prec, VType expected) {
    if (kind(p) == '|' || kind(p) == V_OR || kind(p) == V_FN) {
        VType type = option_type(expected) ? record_of(expected)->fields[0].type : expected;
        if (callback_type(type)) return parse_function_literal(p, line(p), type);
    }
    if (kind(p) == '{') {
        VType item = option_type(expected) ? record_of(expected)->fields[0].type : expected;
        if (map_type(item)) return map_literal(p, item);
    }
    VType empty_type = option_type(expected) ? record_of(expected)->fields[0].type : expected;
    if (array_type(empty_type) && !array_of(empty_type).length && take_empty_array(p))
        return empty_array(p, empty_type);
    if (kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("nil")) &&
        (underlying(expected) == VT_POINTER || callback_type(expected) ||
         (c_pointer(expected) && v_is_c_file(p->program->files[p->file].path)))) {
        v_advance(&p->lex);
        return constant(p, VT_NIL, 0);
    }
    if (array_type(expected) && kind(p) == '[' && peek(p) == '[' && empty_array_depth(p->lex)) {
        enter(p);
        VValue value = array_literal(p, expected);
        p->depth--;
        return value;
    }
    if (kind(p) == '[' && peek(p) != ']' && array_type(expected)) {
        VLexer after = p->lex;
        if (v_skip_group(&after, '[')) {
            bool fixed = after.token.kind == '!';
            if (fixed) v_advance(&after);
            if ((!fixed || array_of(expected).length) && ends_expression(after.token.kind) &&
                !fixed_array_type_followed_by(p->lex, '{') && !fixed_array_type_followed_by(p->lex, '[') &&
                !fixed_array_type_followed_by(p->lex, '(')) {
                enter(p);
                VValue value = array_literal(p, expected);
                p->depth--;
                return value;
            }
        }
    }
    VType before = p->expected_enum, integer = p->expected_integer, branch = p->expected_branch;
    unsigned branch_depth = p->expected_branch_depth;
    if (kind(p) == '[' && array_type(expected)) expected = array_of(expected).element;
    VType payload = option_type(expected) ? record_of(expected)->fields[0].type : expected;
    p->expected_enum = enum_type(payload) ? payload : VT_VOID;
    VType base = numeric_base(expected);
    p->expected_integer = wide_integer(base) ? base : VT_VOID;
    p->expected_branch = p->bindings || callback_type(expected) || expected == VT_USIZE || floating(expected) || tuple_type(expected) || variant_destination(expected) || array_type(expected) ||
        interface_type(single_pointer_target(expected)) || callback_type(single_pointer_target(expected)) ||
        sum_type(single_pointer_target(expected)) || expected == VT_POINTER ||
        (kind(p) == V_UNSAFE && pointer_type(expected)) ||
        (record_type(payload) && (record_of(payload)->anonymous_source || kind(p) == V_IF || kind(p) == V_MATCH))
        ? expected : VT_VOID;
    p->expected_branch_depth = p->depth + 1;
    VValue value = expression(p, min_prec);
    p->expected_enum = before;
    p->expected_integer = integer;
    p->expected_branch = branch;
    p->expected_branch_depth = branch_depth;
    return value;
}

static const VEnumMember *lookup_enum_member(VType type, CfStr name) {
    const VNamedType *named = enum_definition(type);
    const VEnumMember *alternate = NULL;
    /* V accepts both spellings of a keyword, but declarations such as
     * none and @none can coexist. An exact match always wins. */
    for (size_t i = named->enum_first; i < named->enum_first + named->enum_count; i++) {
        const VEnumMember *member = &enum_members.data[i];
        if (cf_str_eq(name, member->name)) return member;
        CfStr plain = name, escaped = member->name;
        if (name.len && name.ptr[0] == '@') {
            plain = member->name;
            escaped = name;
        }
        if (escaped.len == plain.len + 1 && escaped.ptr[0] == '@' &&
            !memcmp(escaped.ptr + 1, plain.ptr, plain.len)) alternate = member;
    }
    return alternate;
}

static int64_t find_enum_member(VType type, VToken name) {
    const VEnumMember *member = lookup_enum_member(type, name.text);
    if (!member) cf_die(name.line, "V: unknown enum member '%.*s' of '%s'", CF_STR_FMT(name.text), alias_of(type)->name);
    return member->value;
}
static int64_t enum_default_value(VType type) {
    const VNamedType *enumeration = enum_definition(type);
    return enumeration->flag_enum ? 0 : enum_members.data[enumeration->enum_first].value;
}
static bool block(VParser *p, VJoin *join);
static VValue comptime_field_value(VParser *p, VToken name);
static VValue comptime_variant_value(VParser *p, VToken name);
static VStaticValue comptime_local_value(const VParser *p, CfStr name);
static VStaticValue parse_comptime_value(VParser *p);
static bool comptime_value_function(VParser *p, VToken name);
static VStaticValue comptime_local_path(VParser *p, VStaticValue value);
static VValue raw_string_literal(VParser *p, int at);
static VToken reflected_method_selector(const VParser *p, VToken token);
static void specialize_reflected_methods(VParser *p, VType type);
static VToken reflected_selector(const VParser *p, VLexer *lex, const VField **declared);
static VToken field_selector(VParser *p, const char *what, const VField **declared);
static bool if_control(VParser *p, VJoin *join);
static bool match_control(VParser *p, VJoin *join);
static bool comptime_control(VParser *p, VJoin *join, bool file_scope);
static bool comptime_match(VParser *p, VJoin *join, bool file_scope);
static bool assignment_start(VParser *p);
static bool statement(VParser *p);
static void register_declarations(VParser *p, bool allow_script);
static VType builtin_type(VToken name);
static VType parse_type(VParser *p);
static VType comptime_anonymous_struct(VParser *p, int at);
static VValue anonymous_literal(VParser *p, VToken start, VType expected);
static VType parse_pointer_target(VParser *p, unsigned depth);
static void check_mutable_parameter(VType type, bool bound, int at);
static VValue prefix(VParser *p);
static VType option_tag(VParser *p, VType payload, int at);
static VStaticValue parse_sizeof(VParser *p, int at);
static VStaticValue parse_offsetof(VParser *p, int at);
static VStaticValue parse_static_value(VParser *p, CfStr name);
static VStaticValue parse_static_expression(VParser *p, CfStr name, int min_prec);
static VStaticValue parse_define_value(VParser *p, int at);
static VStaticValue integer_bits(VType type, uint64_t bits);
static VStaticValue cast_static_value(VStaticValue value, VType type, int at);
static VStaticValue fold_float(VStaticValue left, VStaticValue right, VToken op);
static VStaticValue fold_integer(VStaticValue left, VStaticValue right, VToken op);
static void resolve_alias_type(VParser *p, VType type);
static uint16_t register_function_literal(VParser *p, int at, VType expected);
static VValue function_reference(VParser *p, int id, VToken name);
static void failure_exit(VParser *p, const char *prefix, VValue detail);
static uint32_t reserve_global_storage(VType type, uint32_t size, int at);
static void initialize_scalar_storage(VType type, uint32_t offset, VScalar value);
static void lock_word(VParser *p, VValue address);
static void unlock_word(VParser *p, VValue address);

static const VField allocation_link = {.type = VT_POINTER};
static const VField allocation_payload = {.type = VT_POINTER, .offset = 8};
static const VField owned_string_buffer = {.type = VT_POINTER, .offset = 8};
static const VField owned_string_external = {.type = VT_BOOL, .offset = 16};
enum { V_OWNED_STRING_HEADER = 24 };
static const VField raw_buffer_address = {.type = VT_POINTER};
static const VField raw_buffer_capacity = {.type = VT_USIZE, .offset = 8};
static const VField raw_buffer_adopted = {.type = VT_BOOL, .offset = 16};

static VValue shared_allocation_list(VParser *p, uint32_t *offset, int at) {
    if (*offset == UINT32_MAX) *offset = reserve_global_storage(VT_POINTER, 8, at);
    return (VValue){.type = VT_POINTER, .shared_owner = true,
        .wire = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, *offset)};
}

static VValue application_allocations(VParser *p, int at) {
    return shared_allocation_list(p, &p->allocations_offset, at);
}

static VValue allocate_bytes(VParser *p, VValue size, const char *failure) {
    VValue allocation = native_call(p, "malloc", VT_POINTER, &size, 1, 1);
    VValue present = compare(p, CC_NE, allocation, constant(p, VT_POINTER, 0));
    guard_or_panic(p, present.wire, failure);
    return allocation;
}

static VValue allocate_linked(VParser *p, VValue head, VValue capacity, uint32_t alignment, const char *failure) {
    uint32_t overhead = 16 + (alignment > 8 ? alignment - 1 : 0);
    VValue size = int_op(p, OP_ADD, capacity, constant(p, VT_USIZE, overhead));
    VValue allocation = allocate_bytes(p, size, failure);
    VValue payload = align_address(p, record_at(p, allocation, VT_POINTER, 16), alignment);
    store_field(p, allocation, &allocation_payload, payload);
    if (head.shared_owner) {
        /* Application storage can be allocated by callbacks on different threads. */
        VValue expected = stack_value(p, VT_POINTER, reserve_stack(p, 8, 8));
        VValue previous = {.type = VT_POINTER, .wire = emit(p, OP_ATOMIC_LD, 0, MEM_I64,
                           head.wire, WIRE_NONE, WIRE_NONE, ATOMIC_RELAXED)};
        store_field(p, expected, &allocation_link, previous);
        uint32_t retry = label(p);
        mark(p, retry);
        store_field(p, allocation, &allocation_link, load_field(p, expected, &allocation_link));
        uint16_t linked = emit(p, OP_ATOMIC_CAS, FLAG_BOOL, MEM_I64, head.wire, expected.wire,
                               allocation.wire, ATOMIC_RELEASE | (ATOMIC_RELAXED << ATOMIC_ORDER_BITS));
        branch(p, OP_BRZ, linked, retry);
    } else {
        store_field(p, allocation, &allocation_link, load_field(p, head, &allocation_link));
        store_field(p, head, &allocation_link, allocation);
    }
    return payload;
}

/* Buffers that can escape their creating function live until application exit. */
static VValue allocate_application(VParser *p, VValue capacity, uint32_t alignment, const char *what, int at) {
    if (!has_runtime()) cf_die(at, "V: runtime %s require a V application or test entry point", what);
    return allocate_linked(p, application_allocations(p, at), capacity, alignment, "cannot allocate V application storage");
}

static VValue retain_record_storage(VParser *p, VValue value, int at) {
    VType type = value.type;
    if (borrows_array(type))
        value = transfer_array_value(p, value, application_allocations(p, at));
    VValue size = constant(p, VT_USIZE, record_of(type)->size);
    VValue storage = allocate_application(p, size, storage_alignment(type), "struct references", at);
    storage.type = type;
    copy_record(p, storage, value);
    return storage;
}

static VValue string_allocations(VParser *p, int at) {
    if (!has_runtime()) cf_die(at, "V: runtime strings require a V application or test entry point");
    if (p->strings_offset == UINT32_MAX) p->strings_offset = reserve_global_storage(VT_POINTER, 16, at);
    return shared_allocation_list(p, &p->strings_offset, at);
}

static VValue register_string_allocation(VParser *p, VValue capacity, VValue adopted, int at) {
    VValue size = int_op(p, OP_ADD, capacity, constant(p, VT_USIZE, V_OWNED_STRING_HEADER));
    VValue allocation = allocate_bytes(p, size, "cannot allocate V string storage");
    bool external = adopted.type != VT_VOID;
    VValue buffer = external ? adopted : record_at(p, allocation, VT_POINTER, V_OWNED_STRING_HEADER);
    store_field(p, allocation, &owned_string_buffer, buffer);
    store_field(p, allocation, &owned_string_external, constant(p, VT_BOOL, external));
    VValue head = string_allocations(p, at), lock = record_at(p, head, VT_POINTER, 8);
    lock_word(p, lock);
    store_field(p, allocation, &allocation_link, load_field(p, head, &allocation_link));
    store_field(p, head, &allocation_link, allocation);
    unlock_word(p, lock);
    buffer.type = VT_STRING;
    return buffer;
}

static int string_helper(VParser *p, bool allocate, int at) {
    int *id = allocate ? &p->string_alloc_core : &p->literal_size_core;
    if (*id >= 0) return *id;
    if (g_cf.core_count == MAX_CORES) cf_die(at, "V: too many string helpers");
    *id = (int)g_cf.core_count++;
    functions[*id] = (VFunction){0};
    IPCore *core = &g_cf.cores[*id];
    cf_reset_core(core);
    strcpy(core->name, allocate ? ".Lcf_v_alloc_string" : ".Lcf_v_literal_size");
    core->is_static = core->no_inline = true;
    core->ret_type = abi_type(allocate ? VT_STRING : VT_INT);
    core->num_params = 1;
    core->param_offset = cf_reserve_param_types(1);
    g_cf.param_types[core->param_offset] = abi_type(allocate ? VT_USIZE : VT_POINTER);
    return *id;
}

static void lower_string_helper(VParser *p, int id) {
    p->core = &g_cf.cores[id];
    p->core->start_node = g_cf.node_count;
    VValue result;
    if (id == p->string_alloc_core) {
        VValue capacity = read_slot(p, VT_USIZE, typed_slot(p, VT_USIZE));
        result = register_string_allocation(p, capacity, (VValue){0}, line(p));
    } else {
        VValue pointer = read_slot(p, VT_POINTER, typed_slot(p, VT_POINTER));
        for (size_t i = 0; i < binary_literals.count; i++) {
            VBinaryLiteral entry = binary_literals.data[i];
            uint32_t next = label(p);
            branch(p, OP_BRZ, compare(p, CC_EQ, pointer, literal(p, entry.offset)).wire, next);
            emit(p, OP_RET, 0, 0, constant(p, VT_INT, entry.length).wire, WIRE_NONE, WIRE_NONE, 0);
            mark(p, next);
        }
        result = constant(p, VT_INT, -1);
    }
    emit(p, OP_RET, 0, 0, result.wire, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
}

static VValue allocate_string(VParser *p, VValue capacity, int at) {
    if (!has_runtime()) cf_die(at, "V: runtime strings require a V application or test entry point");
    return call(p, OP_CORE_CALL, string_helper(p, true, at), VT_STRING, &capacity, 1, 1);
}

static void adopt_raw_buffer(VParser *p, VValue buffer, VValue storage, int at) {
    uint32_t done = label(p);
    branch(p, OP_BRNZ, load_field(p, storage, &raw_buffer_adopted).wire, done);
    register_string_allocation(p, constant(p, VT_USIZE, 0), buffer, at);
    store_field(p, storage, &raw_buffer_adopted, constant(p, VT_BOOL, 1));
    mark(p, done);
}

static VValue allocate_string_reference(VParser *p, VValue value, VType type, int at) {
    VValue storage = allocate_application(p, constant(p, VT_USIZE, 8), 8, "string references", at);
    store_field(p, storage, &(VField){.type = value.type}, value);
    storage.type = type;
    storage.string_size = value.string_size;
    return storage;
}

static VValue read_string_reference(VParser *p, VValue reference, VType target) {
    VValue text = load_field(p, reference, &(VField){.type = target});
    text.string_size = reference.string_size;
    return text;
}

static VValue address_string_local(VParser *p, uint16_t index, int at) {
    const VLocal *local = &p->locals[index];
    if (local->element_ref) cf_die(at, "V: references to mutable string iteration elements are unsupported");
    VType type = typed_pointer_tag(local->type, 1, at);
    VValue storage = read_slot(p, VT_POINTER, index);
    VValue initial = stack_value(p, VT_POINTER, local->string_offset);
    /* A reference can outlive this frame. Move the string's pointer cell
     * into application-owned storage the first time its address is taken. */
    uint32_t ready = label(p);
    branch(p, OP_BRNZ, compare(p, CC_NE, storage, initial).wire, ready);
    VValue current = load_field(p, storage, &(VField){.type = local->type});
    write_slot(p, index, allocate_string_reference(p, current, type, at));
    mark(p, ready);
    if (local->string_size) write_string_size(p, local->string_size, (VValue){0});
    return read_slot(p, type, index);
}

static VValue address_scalar_local(VParser *p, const VLocal *local, int at) {
    if (!local->scalar_address_slot) {
        if (!p->unsafe) cf_die(at, "V: safe scalar references require an application entry point");
        return scalar_local_address(p, local);
    }
    uint16_t slot = local->scalar_address_slot - 1;
    VValue address = read_slot(p, VT_POINTER, slot);
    VValue initial = stack_value(p, VT_POINTER, local->scalar_offset - 1);
    uint32_t ready = label(p);
    branch(p, OP_BRNZ, compare(p, CC_NE, address, initial).wire, ready);
    VValue size = constant(p, VT_USIZE, cf_type_size(abi_type(local->type)));
    VValue retained = allocate_application(p, size, 8, "scalar references", at);
    VField field = {.type = local->type};
    store_field(p, retained, &field, load_field(p, address, &field));
    write_slot(p, slot, retained);
    mark(p, ready);
    return read_slot(p, VT_POINTER, slot);
}

static void release_allocations(VParser *p, VValue head) {
    uint16_t current = typed_slot(p, VT_POINTER);
    write_slot(p, current, load_field(p, head, &allocation_link));
    store_field(p, head, &allocation_link, constant(p, VT_POINTER, 0));
    uint32_t loop = label(p), done = label(p);
    mark(p, loop);
    VValue allocation = read_slot(p, VT_POINTER, current);
    branch(p, OP_BRZ, allocation.wire, done);
    write_slot(p, current, load_field(p, allocation, &allocation_link));
    native_call(p, "free", VT_VOID, &allocation, 1, 1);
    jump(p, loop);
    mark(p, done);
}

static void release_string_allocation(VParser *p, VValue allocation) {
    uint32_t inline_buffer = label(p);
    branch(p, OP_BRZ, load_field(p, allocation, &owned_string_external).wire, inline_buffer);
    VValue buffer = load_field(p, allocation, &owned_string_buffer);
    native_call(p, "free", VT_VOID, &buffer, 1, 1);
    mark(p, inline_buffer);
    native_call(p, "free", VT_VOID, &allocation, 1, 1);
}

static void release_owned_strings(VParser *p) {
    VValue head = string_allocations(p, 0), lock = record_at(p, head, VT_POINTER, 8);
    uint16_t current = typed_slot(p, VT_POINTER);
    lock_word(p, lock);
    write_slot(p, current, load_field(p, head, &allocation_link));
    store_field(p, head, &allocation_link, constant(p, VT_POINTER, 0));
    unlock_word(p, lock);
    uint32_t loop = label(p), done = label(p);
    mark(p, loop);
    VValue allocation = read_slot(p, VT_POINTER, current);
    branch(p, OP_BRZ, allocation.wire, done);
    write_slot(p, current, load_field(p, allocation, &allocation_link));
    release_string_allocation(p, allocation);
    jump(p, loop);
    mark(p, done);
}

static VValue take_string_allocation(VParser *p, VValue text, int at) {
    VValue head = string_allocations(p, at), lock = record_at(p, head, VT_POINTER, 8);
    uint16_t link_slot = typed_slot(p, VT_POINTER);
    lock_word(p, lock);
    write_slot(p, link_slot, head);
    uint32_t loop = label(p), found = label(p), unlock = label(p);
    mark(p, loop);
    VValue link = read_slot(p, VT_POINTER, link_slot);
    VValue allocation = load_field(p, link, &allocation_link);
    branch(p, OP_BRZ, allocation.wire, unlock);
    VValue buffer = load_field(p, allocation, &owned_string_buffer);
    text.type = VT_POINTER;
    branch(p, OP_BRNZ, compare(p, CC_EQ, text, buffer).wire, found);
    write_slot(p, link_slot, allocation);
    jump(p, loop);
    mark(p, found);
    store_field(p, link, &allocation_link, load_field(p, allocation, &allocation_link));
    mark(p, unlock);
    unlock_word(p, lock);
    return allocation;
}

static void begin_array_scope(VParser *p) {
    p->array_scope = stack_value(p, VT_POINTER, reserve_stack(p, 8, 8));
    store_field(p, p->array_scope, &allocation_link, constant(p, VT_POINTER, 0));
    p->array_scope_used = false;
}

static void end_array_scope(VParser *p) {
    if (p->array_scope_used) release_allocations(p, p->array_scope);
}

static VValue empty_array(VParser *p, VType type) {
    if (empty_array_offset == UINT32_MAX) {
        size_t padding = (8 - g_cf.str_used % 8) % 8;
        uint32_t offset = cf_reserve_literal(padding + V_ARRAY_HEADER);
        memset(g_cf.str_pool + offset, 0, padding + V_ARRAY_HEADER);
        empty_array_offset = offset + (uint32_t)padding;
    }
    VValue value = literal(p, empty_array_offset);
    value.type = type;
    return value;
}

static VValue array_length(VParser *p, VValue array) {
    uint32_t length = array_of(array.type).length;
    if (length) return constant(p, VT_INT, length);
    uint16_t wire = emit(p, OP_MEM_LD, FLAG_PURE, field_memory(VT_INT), array.wire,
                         WIRE_NONE, WIRE_NONE, V_ARRAY_LENGTH);
    return (VValue){.type = VT_INT, .wire = wire};
}

static VValue array_capacity(VParser *p, VValue array) {
    uint32_t length = array_of(array.type).length;
    if (length) return constant(p, VT_INT, length);
    return load_field(p, array, &(VField){.type = VT_INT, .offset = V_ARRAY_CAPACITY});
}

static uint16_t array_data(VParser *p, VValue array) {
    return emit(p, OP_MEM_LD, FLAG_PURE, MEM_I64, array.wire, WIRE_NONE, WIRE_NONE, 0);
}

static VValue array_flags(VParser *p, VValue array) {
    return load_field(p, array, &(VField){.type = array_flags_type, .offset = V_ARRAY_FLAGS});
}

static void store_array_flags(VParser *p, VValue array, VValue flags) {
    store_field(p, array, &(VField){.type = array_flags_type, .offset = V_ARRAY_FLAGS}, flags);
}

static VValue owned_array_flags(VParser *p, VValue array) {
    VValue value = array_flags(p, array);
    value.wire = op(p, OP_AND, value.wire, constant(p, array_flags_type, (uint32_t)~V_ARRAY_IS_SLICE).wire);
    return value;
}

static void init_array_capacity(VParser *p, VValue array, uint16_t data, VValue length, VValue capacity,
                                VValue offset, VValue flags) {
    emit(p, OP_MEM_ST, 0, MEM_I64, array.wire, WIRE_NONE, data, 0);
    emit(p, OP_MEM_ST, 0, field_memory(VT_INT), array.wire, WIRE_NONE, length.wire, V_ARRAY_LENGTH);
    emit(p, OP_MEM_ST, 0, field_memory(VT_INT), array.wire, WIRE_NONE, capacity.wire, V_ARRAY_CAPACITY);
    /* Zero the padding after flags as descriptors are compared bytewise. */
    emit(p, OP_MEM_ST, 0, MEM_I64, array.wire, WIRE_NONE, flags.wire, V_ARRAY_FLAGS);
    store_field(p, array, &array_offset_field, offset);
    if (array_type(array.type))
        store_field(p, array, &array_element_size, constant(p, VT_INT, element_stride(array_of(array.type).element)));
}

static void init_array_owner(VParser *p, VValue array, VValue owner) {
    store_field(p, array, &array_field_owner, owner);
    store_field(p, array, &array_field_writer, constant(p, VT_POINTER, 0));
}

static void init_array_backing(VParser *p, VValue array) {
    VValue marker = record_at(p, array, VT_POINTER, V_ARRAY_HAS_SLICES);
    store_field(p, marker, &array_has_slices, constant(p, VT_BOOL, 0));
    store_field(p, array, &array_slice_marker, marker);
    store_field(p, array, &array_external_data, constant(p, VT_BOOL, 0));
    store_field(p, array, &array_data_owner, constant(p, VT_POINTER, 0));
}

static VValue share_array_backing(VParser *p, VValue to, VValue from) {
    VValue marker = load_field(p, from, &array_slice_marker);
    store_field(p, to, &array_slice_marker, marker);
    store_field(p, to, &array_external_data, load_field(p, from, &array_external_data));
    store_field(p, to, &array_data_owner, load_field(p, from, &array_data_owner));
    return marker;
}

static void init_array(VParser *p, VValue array, uint16_t data, VValue length) {
    init_array_capacity(p, array, data, length, length, constant(p, VT_USIZE, 0), constant(p, array_flags_type, 0));
    init_array_owner(p, array, constant(p, VT_POINTER, 0));
    init_array_backing(p, array);
}

static VValue snapshot_array(VParser *p, VValue array) {
    VValue copy = stack_value(p, array.type, reserve_stack(p, V_ARRAY_HEADER, 8));
    cf_ir_copy_bytes(copy.wire, array.wire, V_ARRAY_HEADER, 8, 32, 0, 0);
    init_array_owner(p, copy, constant(p, VT_POINTER, 0));
    if (array.snapshot_data)
        emit(p, OP_MEM_ST, 0, MEM_I64, copy.wire, WIRE_NONE, array.snapshot_data - 1, 0);
    copy.snapshot_data = array.snapshot_data ? array.snapshot_data : array_data(p, array) + 1;
    return copy;
}

static uint16_t store_array_binding(VParser *p, VValue binding, VValue array, VValue owner) {
    uint16_t data = array.snapshot_data ? array.snapshot_data - 1 : array_data(p, array);
    cf_ir_copy_bytes(binding.wire, array.wire, V_ARRAY_DESCRIPTOR_SIZE, 8, 32, 0, 0);
    if (array.snapshot_data) emit(p, OP_MEM_ST, 0, MEM_I64, binding.wire, WIRE_NONE, data, 0);
    init_array_owner(p, binding, owner);
    share_array_backing(p, binding, array);
    return data;
}

static VValue new_array_binding(VParser *p, VValue array, VValue owner) {
    VValue binding = allocate_linked(p, owner, constant(p, VT_USIZE, V_ARRAY_HEADER), 8,
                                     "cannot allocate V array header");
    binding.type = array.type;
    store_array_binding(p, binding, array, owner);
    return binding;
}

static VValue borrow_array_view(VParser *p, VType type, VValue array) {
    VValue view = new_record(p, type);
    uint16_t data = array_data(p, array);
    VValue length = array_length(p, array), capacity = array_capacity(p, array);
    init_array_capacity(p, view, data, length, capacity, load_field(p, array, &array_offset_field), array_flags(p, array));
    init_array_owner(p, view, constant(p, VT_POINTER, 0));
    share_array_backing(p, view, array);
    VValue size = constant(p, VT_INT, element_stride(array_of(array.type).element));
    store_field(p, view, &array_element_size, size);
    return view;
}

static const VGlobal *find_global(uint16_t module, CfStr name) {
    for (size_t i = 0; i < globals.count; i++) {
        const VGlobal *global = &globals.data[i];
        if (global->module == module && cf_str_eq(global->name, name)) return global;
    }
    return NULL;
}

/* V __global names are available throughout the program. Prefer declarations
 * in the referencing module, including a constant with the same spelling. */
static const VGlobal *visible_global(const VParser *p, CfStr name) {
    uint16_t module = current_module(p);
    const VGlobal *other = NULL;
    for (size_t i = 0; i < globals.count; i++) {
        const VGlobal *global = &globals.data[i];
        if (!cf_str_eq(global->name, name)) continue;
        if (global->module == module) return global;
        if (!global->c_initializer.kind) other = global;
    }
    if (!other || find_constant(module, name)) return NULL;
    int imported = v_find_import(&p->program->files[p->file], name, true);
    return imported >= 0 && find_constant((uint16_t)imported, name) ? NULL : other;
}

/* Local and global variables shadow the module name. A same-named
 * constant is a receiver only when the module has no such constant. */
static const VConstant *current_module_constant(VParser *p, CfStr name, VLexer *path) {
    uint16_t module = current_module(p);
    if (path->token.kind != '.' || module >= p->program->module_count ||
        !cf_str_eq(name, p->program->modules[module].name) || find_global(module, name)) return NULL;
    VLexer member = *path;
    v_advance(&member);
    if (member.token.kind != V_NAME) return NULL;
    const VConstant *value = find_constant(module, member.token.text);
    if (value) {
        v_advance(&member);
        *path = member;
    }
    return value;
}

/* Register an extern *object* (`@[c_extern] __global C.name Type`) with the
 * same is_var convention the C/HolyC frontends use: its address is an
 * OP_CORE_ADDR (aux=1) on this extern, resolved by dlsym at JIT time or by
 * a relocation in object/image output. */
static uint16_t declare_external_var(VParser *p, CfStr name, VType type, int at) {
    if (name.len >= CF_IDENT_SIZE)
        cf_die(at, "V: extern variable name '%.*s' is too long", CF_STR_FMT(name));
    char symbol[CF_IDENT_SIZE];
    cf_str_terminate(symbol, name);
    for (uint32_t id = 0; id < g_cf.extern_count; id++) {
        if (strcmp(g_cf.externs[id].name, symbol)) continue;
        if (!g_cf.externs[id].is_var)
            cf_die(at, "V: c_extern global '%s' conflicts with a C function of the same name", symbol);
        return (uint16_t)id;
    }
    if (g_cf.extern_count >= MAX_EXTERNS) cf_die(at, "V: too many external variables");
    uint32_t id = g_cf.extern_count++;
    memset(&g_cf.externs[id], 0, sizeof(g_cf.externs[id]));
    cf_str_terminate(g_cf.externs[id].name, name);
    g_cf.externs[id].is_var = 1;
    g_cf.externs[id].ret_type = abi_type(type);
    (void)p;
    return (uint16_t)id;
}

static VValue global_address(VParser *p, const VGlobal *global) {
    if (global->c_extern)
        return (VValue){.type = VT_POINTER,
                        .wire = emit(p, OP_CORE_ADDR, FLAG_PURE, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                     global->c_address)};
    if (global->c_initializer.kind)
        return call(p, OP_EXTERN_CALL, global->c_address, global->type, NULL, 0, 0);
    return (VValue){.type = VT_POINTER,
                    .wire = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0,
                                 WIRE_NONE, WIRE_NONE, WIRE_NONE, global->offset)};
}

static VValue global_value(VParser *p, const VGlobal *global) {
    if (global->c_initializer.kind) cf_die(line(p), "V: use a C-initialized global by address");
    VValue address = global_address(p, global);
    if (map_type(global->type) || result_type(global->type)) {
        address.type = global->type;
        address.writable = true;
        return address;
    }
    if (!array_type(global->type)) {
        VValue value = load_field(p, address, &(VField){.type = global->type});
        value.writable = record_type(single_pointer_target(value.type));
        if (record_type(value.type)) {
            if (kind(p) == '.' && !option_type(value.type)) {
                value.writable = value.addressable_record = value.stable_record = true;
            } else value = snapshot_record(p, value);
            value.global_record = !option_type(value.type);
        }
        return value;
    }
    uint32_t length = array_of(global->type).length;
    if (!length) {
        address.type = global->type;
        VValue value = snapshot_array(p, address);
        value.array_binding = address.wire + 1;
        value.writable = true;
        return value;
    }
    VValue value = stack_value(p, global->type, reserve_stack(p, V_ARRAY_HEADER, 8));
    init_array(p, value, address.wire, constant(p, VT_INT, length));
    value.writable = true;
    return value;
}

static uint32_t element_stride(VType element) {
    if (underlying(element) == VT_STRING) return string_descriptor_size();
    return record_type(element) ? record_of(element)->size : cf_type_size(abi_type(element));
}

static VValue allocate_array(VParser *p, VType type, VValue length, VValue capacity, VValue owner) {
    VType element = array_of(type).element;
    uint32_t alignment = storage_alignment(element);
    uint32_t header = align_size(V_ARRAY_HEADER, alignment);
    uint16_t stride = constant(p, VT_USIZE, element_stride(element)).wire;
    VValue bytes = {.type = VT_USIZE, .wire = op(p, OP_MUL, capacity.wire, stride)};
    VValue size = int_op(p, OP_ADD, bytes, constant(p, VT_USIZE, header));
    VValue array = allocate_linked(p, owner, size, alignment, "cannot allocate V array");
    VValue data = record_at(p, array, VT_POINTER, header);
    array.type = type;
    init_array_capacity(p, array, data.wire, length, capacity, constant(p, VT_USIZE, 0), constant(p, array_flags_type, 0));
    init_array_owner(p, array, constant(p, VT_POINTER, 0));
    init_array_backing(p, array);
    store_field(p, array, &array_data_owner, owner);
    return array;
}

static VValue reserve_array_literal(VParser *p, VType type, uint32_t count) {
    VType element = array_of(type).element;
    uint32_t stride = element_stride(element);
    uint32_t alignment = storage_alignment(element);
    if (alignment < 8) alignment = 8;
    uint32_t header = align_size(V_ARRAY_HEADER, alignment);
    if (count > (INT32_MAX - header) / stride)
        cf_die(line(p), "V: array literal is too large");
    /* An appended dynamic literal can outlive this loop iteration. */
    if (p->loop && !array_of(type).length) {
        p->array_scope_used = true;
        VValue length = constant(p, VT_INT, count);
        return allocate_array(p, type, length, length, p->array_scope);
    }
    uint32_t size = header + count * stride;
    VValue array = align_address(p, stack_value(p, type, reserve_stack(p, size, alignment)), alignment);
    uint16_t data = record_at(p, array, VT_POINTER, header).wire;
    init_array(p, array, data, constant(p, VT_INT, count));
    if (!array_of(type).length) store_field(p, array, &array_data_owner, p->array_scope);
    return array;
}

static void store_array_literal_element(VParser *p, VValue array, uint32_t index, VValue value) {
    uint32_t offset = align_size(V_ARRAY_HEADER, storage_alignment(array_of(array.type).element)) +
                      index * element_stride(value.type);
    store_field(p, array, &(VField){.type = value.type, .offset = offset}, value);
}

static uint16_t offset_elements(VParser *p, uint16_t data, VValue index, VType element) {
    uint16_t bytes = op(p, OP_MUL, index.wire, constant(p, VT_USIZE, element_stride(element)).wire);
    return op(p, OP_ADD, data, bytes);
}

typedef struct {
    VLexer expression;
    const char *end;
} VArrayInitializer;

static VValue array_initial_element(VParser *p, VType type, uint16_t index, const VArrayInitializer *init) {
    if (!init) return default_value(p, type);
    VLexer after = p->lex;
    int local = p->local;
    /* The legacy spelling it denotes the same slot, only inside init. */
    p->locals[index] = (VLocal){.name = CF_STR_INIT("index"), .type = VT_INT, .previous = local,
                                .initializer_index = true, .implicit = true};
    p->local = index;
    p->lex = init->expression;
    int at = line(p);
    VValue value = typed_expression(p, 1, type);
    if (token(p).text.ptr != init->end) cf_die(line(p), "V: expected the end of the array initializer");
    value = coerce(p, type, value, at, false);
    p->local = local;
    p->lex = after;
    return value;
}

static void fill_array(VParser *p, VValue array, VValue element, const VArrayInitializer *init) {
    VType type = array_of(array.type).element;
    uint16_t data = array_data(p, array), counter = slot(p);
    VValue limit = array_length(p, array), one = constant(p, VT_INT, 1);
    write_slot(p, counter, constant(p, VT_INT, 0));
    uint32_t head = label(p), done = label(p);
    mark(p, head);
    VValue index = read_slot(p, VT_INT, counter);
    branch(p, OP_BRNZ, compare(p, CC_GE, index, limit).wire, done);
    VValue item = element.type ? element : array_initial_element(p, type, counter, init);
    if (borrows_array(type)) {
        /* Each entry owns its nested arrays, even when the initializer is shared. */
        item = transfer_array_value(p, item, p->array_scope);
        p->array_scope_used = true;
    }
    VValue address = {.type = VT_POINTER, .wire = offset_elements(p, data, index, type)};
    store_field(p, address, &(VField){.type = type}, item);
    write_slot(p, counter, int_op(p, OP_ADD, index, one));
    jump(p, head);
    mark(p, done);
}

static void set_local_map_owner(VParser *p, VValue map) {
    store_field(p, map, &map_owner_field, p->array_scope);
    p->array_scope_used = true;
}

static VValue lower_static_value(VParser *p, VStaticValue value) {
    if (int128_type(value.type)) return scalar_value(p, value.type, value.value);
    if (map_type(value.type)) {
        VValue map = new_record(p, value.type);
        const VRecord *record = record_of(value.type);
        for (unsigned column = 0; column < 2; column++) {
            const VField *field = &record->fields[column];
            VValue array = value.count ? reserve_array_literal(p, field->type, value.count)
                                      : new_array_binding(p, empty_array(p, field->type), p->array_scope);
            for (uint32_t i = 0; i < value.count; i++) {
                VValue element = lower_static_value(p, array_constants.data[value.first + 2 * i + column]);
                store_array_literal_element(p, array, i, element);
            }
            store_field(p, map, field, array);
        }
        set_local_map_owner(p, map);
        return map;
    }
    if (record_type(value.type)) {
        const VRecord *record = record_of(value.type);
        VValue result = new_record(p, value.type);
        size_t initialized = begin_field_set(record, line(p));
        for (uint32_t i = 0; i < record->field_count; i++) {
            VStaticValue field = array_constants.data[value.first + i];
            if (!field.type) continue;
            initialized_fields.data[initialized + i] = true;
            store_field(p, result, &record->fields[i], lower_static_value(p, field));
        }
        initialize_fields(p, record, result, initialized);
        initialized_fields.count = initialized;
        return result;
    }
    if (!array_type(value.type)) return scalar_value(p, value.type, value.value);
    if (!value.count) return empty_array(p, value.type);
    VValue array = reserve_array_literal(p, value.type, value.count);
    if (value.repeated) {
        VStaticValue initial = array_constants.data[value.first];
        VValue element = initial.type ? lower_static_value(p, initial) : default_value(p, array_of(value.type).element);
        fill_array(p, array, element, NULL);
        return array;
    }
    for (uint32_t i = 0; i < value.count; i++) {
        VValue element = lower_static_value(p, array_constants.data[value.first + i]);
        store_array_literal_element(p, array, i, element);
    }
    return array;
}

static VValue element_address(VParser *p, VValue array, VValue index) {
    VType element = array_of(array.type).element;
    uint16_t data = array.snapshot_data ? array.snapshot_data - 1 : array_data(p, array);
    VValue address = {.type = VT_POINTER, .writable = array.writable,
                      .wire = offset_elements(p, data, index, element)};
    if (array_type(element) && !array_of(element).length) {
        address.element_owner = array.element_owner;
        if (!address.element_owner && array.writable && array_of(array.type).length)
            address.element_owner = application_allocations(p, line(p)).wire + 1;
        if (array.array_binding) {
            VValue binding = {.type = array.type, .wire = array.array_binding - 1};
            address.element_owner = load_field(p, binding, &array_field_owner).wire + 1;
        }
    }
    return address;
}

static VValue load_element(VParser *p, VValue list, VValue index) {
    if (underlying(list.type) == VT_STRING) {
        uint16_t address = op(p, OP_ADD, list.wire, index.wire);
        return (VValue){.type = VT_BYTE, .wire = emit(p, OP_MEM_LD, FLAG_PURE, MEM_U8, address,
                                                    WIRE_NONE, WIRE_NONE, 0)};
    }
    VValue address = element_address(p, list, index);
    VValue value = load_field(p, address, &(VField){.type = array_of(list.type).element, .mutable = true});
    if (underlying(value.type) == VT_STRING && binary_literals.count) {
        int id = string_helper(p, false, line(p));
        VValue size = call(p, OP_CORE_CALL, id, VT_INT, &value, 1, 1);
        value.string_size = size.wire + 1;
    }
    return value;
}

static VValue transfer_array(VParser *p, VValue source, VValue owner, VRecordOperation operation, bool binding) {
    VType element = array_of(source.type).element;
    VValue length = array_length(p, source), capacity = array_capacity(p, source);
    VValue flags = owned_array_flags(p, source);
    uint16_t result = typed_slot(p, source.type);
    uint32_t done = label(p);
    if (operation != V_RECORD_CLONE) {
        uint32_t owned = label(p);
        VValue borrow = load_field(p, source, &array_external_data);
        /* Dynamic arrays copy their headers but share backing when its
         * lifetime covers the destination. Fixed arrays have value semantics. */
        if (operation == V_RECORD_SHARE && !array_of(source.type).length) {
            VValue backing = load_field(p, source, &array_data_owner);
            VValue same = compare(p, CC_EQ, backing, owner);
            borrow.wire = op(p, OP_OR, borrow.wire, same.wire);
            if (has_runtime()) {
                VValue global = compare(p, CC_EQ, backing, application_allocations(p, line(p)));
                borrow.wire = op(p, OP_OR, borrow.wire, global.wire);
            }
        }
        branch(p, OP_BRZ, borrow.wire, owned);
        write_slot(p, result, new_array_binding(p, source, owner));
        jump(p, done);
        mark(p, owned);
    }
    /* Even an empty array needs a distinct header when returned by address. */
    if (!binding) {
        write_slot(p, result, empty_array(p, source.type));
        branch(p, OP_BRZ, op(p, OP_OR, capacity.wire, flags.wire), done);
    }
    VValue array = allocate_array(p, source.type, length, capacity, owner);
    if (binding) store_field(p, array, &array_field_owner, owner);
    store_array_flags(p, array, flags);
    VValue data = {.type = VT_POINTER, .wire = array_data(p, array)};
    if (!borrows_array(element)) {
        uint32_t copied = label(p);
        branch(p, OP_BRZ, length.wire, copied);
        uint16_t stride = constant(p, VT_USIZE, element_stride(element)).wire;
        VValue bytes = {.type = VT_USIZE, .wire = op(p, OP_MUL, length.wire, stride)};
        VValue input = {.type = VT_POINTER, .wire = array_data(p, source)};
        VValue args[] = {data, input, bytes};
        native_call(p, "memcpy", VT_POINTER, args, 3, 3);
        mark(p, copied);
    } else {
        uint16_t counter = slot(p);
        uint32_t head = label(p), finish = label(p);
        write_slot(p, counter, constant(p, VT_INT, 0));
        mark(p, head);
        VValue index = read_slot(p, VT_INT, counter);
        branch(p, OP_BRNZ, compare(p, CC_GE, index, length).wire, finish);
        VValue item = copy_array_value(p, load_element(p, source, index), owner, operation);
        VValue dest = {.type = VT_POINTER, .wire = offset_elements(p, data.wire, index, element)};
        store_field(p, dest, &(VField){.type = element}, item);
        write_slot(p, counter, int_op(p, OP_ADD, index, constant(p, VT_INT, 1)));
        jump(p, head);
        mark(p, finish);
    }
    write_slot(p, result, array);
    mark(p, done);
    return read_slot(p, source.type, result);
}

static VValue retain_local_array(VParser *p, VValue value, int at, bool retain_backing) {
    if (retain_backing) return transfer_array(p, value, application_allocations(p, at), V_RECORD_TRANSFER, true);
    /* A slice, including one selected by an expression, must keep its
     * byte offset and alias the original data. Returned slice references
     * are copied out of this scope by retain_returned_array_reference. */
    uint16_t slot = typed_slot(p, value.type);
    uint32_t slice = label(p), done = label(p);
    uint16_t mask = constant(p, array_flags_type, V_ARRAY_IS_SLICE).wire;
    branch(p, OP_BRNZ, op(p, OP_AND, array_flags(p, value).wire, mask), slice);
    write_slot(p, slot, transfer_array(p, value, application_allocations(p, at), V_RECORD_TRANSFER, true));
    jump(p, done);
    mark(p, slice);
    write_slot(p, slot, new_array_binding(p, value, p->array_scope));
    p->array_scope_used = true;
    mark(p, done);
    return read_slot(p, value.type, slot);
}

typedef struct {
    VType type;
    uint16_t id;
    VRecordOperation operation;
} VRecordHelper;

static CF_VEC(VRecordHelper) record_helpers;

/* A record can contain an array of its own type, directly or through
 * another record. Emit a call at that boundary so recursion follows the
 * live elements at run time, instead of expanding the type indefinitely. */
static uint16_t record_helper(VType type, VRecordOperation operation, int at) {
    if (operation != V_SCALAR_STR) type = underlying(type);
    for (size_t i = 0; i < record_helpers.count; i++) {
        VRecordHelper helper = record_helpers.data[i];
        if (helper.type == type && helper.operation == operation) return helper.id;
    }
    if (g_cf.core_count == MAX_CORES) cf_die(at, "V: too many record helpers");
    uint16_t id = (uint16_t)g_cf.core_count++;
    V_RESERVE(record_helpers, record_helpers.count + 1, at, "V: cannot collect record helpers");
    record_helpers.data[record_helpers.count++] = (VRecordHelper){type, id, operation};
    functions[id] = (VFunction){0};
    IPCore *core = &g_cf.cores[id];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), ".Lcf_v_record_%u", id);
    core->is_static = true;
    core->no_inline = true;
    bool predicate = operation == V_RECORD_EQUAL || operation == V_INTERFACE_CAST || operation == V_ERROR_CAST;
    core->ret_type = abi_type(predicate ? VT_BOOL : operation == V_MAP_INDEX ? VT_INT : VT_VOID);
    core->num_params = predicate || operation == V_MAP_INDEX ? 2 : 3;
    if (operation == V_RECORD_TYPE_NAME || operation == V_RECORD_STR || operation == V_SCALAR_STR) {
        core->ret_type = abi_type(VT_STRING);
        core->num_params = 1;
    }
    core->param_offset = cf_reserve_param_types(core->num_params);
    for (unsigned i = 0; i < core->num_params; i++) g_cf.param_types[core->param_offset + i] = abi_type(VT_POINTER);
    if (operation == V_RECORD_DISPLAY) {
        core->ret_type = abi_type(VT_STRING);
        g_cf.param_types[core->param_offset + 2] = abi_type(VT_INT);
    } else if (operation == V_MAP_SET || operation == V_MAP_INDEX) {
        const VRecord *record = record_of(type);
        for (unsigned i = 1; i < core->num_params; i++)
            g_cf.param_types[core->param_offset + i] = abi_type(array_of(record->fields[i - 1].type).element);
    }
    return id;
}

static VValue copy_array_value(VParser *p, VValue value, VValue owner, VRecordOperation operation) {
    if (!borrows_array(value.type)) return value;
    if (underlying(value.type) == VT_ARRAY_VIEW)
        cf_die(line(p), "V: an untyped array view cannot be returned");
    enter(p);
    VValue result;
    if (array_type(value.type)) {
        result = transfer_array(p, value, owner, operation, false);
    } else {
        result = new_record(p, value.type);
        uint16_t id = record_helper(value.type, operation, line(p));
        VValue args[] = {result, value, owner};
        call(p, OP_CORE_CALL, id, VT_VOID, args, 3, 3);
    }
    p->depth--;
    return result;
}

static void lower_record_copy(VParser *p, VValue result, VValue value, VRecordOperation operation) {
    VValue owner = read_slot(p, VT_POINTER, typed_slot(p, VT_POINTER));
    owner.shared_owner = true;
    const VRecord *record = record_of(value.type);
    if (record->is_sum) copy_record(p, result, value);
    uint32_t count = record->field_count;
    if (record->is_map) {
        /* Map copies share both growable headers when the source owner
         * outlives the copy. A clone always gets independent headers. */
        if (operation == V_RECORD_SHARE) {
            uint32_t separate = label(p);
            VValue source_owner = load_field(p, value, &map_owner_field);
            uint16_t shared = compare(p, CC_EQ, source_owner, owner).wire;
            if (has_runtime()) {
                VValue global = application_allocations(p, line(p));
                shared = op(p, OP_OR, shared, compare(p, CC_EQ, source_owner, global).wire);
            }
            branch(p, OP_BRZ, shared, separate);
            copy_record(p, result, value);
            emit(p, OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
            mark(p, separate);
        }
        store_field(p, result, &map_owner_field, owner);
        for (unsigned i = 0; i < 2; i++) {
            const VField *field = &record->fields[i];
            VValue source = load_field(p, value, field);
            store_field(p, result, field, transfer_array(p, source, owner, operation, true));
        }
        emit(p, OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        return;
    }
    for (uint32_t i = 0; i < count; i++) {
        const VField *field = &record->fields[i];
        if (field->shared) {
            VField pointer = {.type = VT_POINTER, .offset = field->offset};
            store_field(p, result, &pointer, load_field(p, value, &pointer));
            continue;
        }
        uint32_t skip = UINT32_MAX;
        if (record->is_sum) {
            if (!borrows_array(field->type)) continue;
            VValue tag = load_field(p, value, &sum_tag_field);
            uint16_t active = compare(p, CC_EQ, tag, constant(p, VT_INT, record->is_option ? 1 : i)).wire;
            skip = label(p);
            branch(p, OP_BRZ, active, skip);
        }
        VValue source = load_field(p, value, field);
        /* When two fields describe the same array, keep a single backing
         * copy even when the record moves into its caller's scope. */
        if (operation == V_RECORD_SHARE && field->array_binding && !record->is_sum) {
            for (uint32_t j = 0; j < i; j++) {
                const VField *prior = &record->fields[j];
                if (!prior->array_binding || prior->type != field->type || prior->shared) continue;
                if (skip == UINT32_MAX) skip = label(p);
                uint32_t next = label(p);
                VValue args[] = {record_at(p, value, VT_POINTER, field->offset),
                                 record_at(p, value, VT_POINTER, prior->offset),
                                 constant(p, VT_USIZE, V_ARRAY_DESCRIPTOR_SIZE)};
                branch(p, OP_BRNZ, native_call(p, "memcmp", VT_INT, args, 3, 3).wire, next);
                VValue copy = record_at(p, result, prior->type, prior->offset);
                store_array_binding(p, record_at(p, result, field->type, field->offset), copy, owner);
                jump(p, skip);
                mark(p, next);
            }
        }
        VValue item = copy_array_value(p, source, owner, operation);
        if (field->array_binding) {
            store_array_binding(p, record_at(p, result, field->type, field->offset), item, owner);
        } else {
            store_field(p, result, field, item);
        }
        if (skip != UINT32_MAX) mark(p, skip);
    }
    emit(p, OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
}

static VValue transfer_array_value(VParser *p, VValue value, VValue owner) {
    return copy_array_value(p, value, owner, V_RECORD_TRANSFER);
}

static VValue clone_bound_slice(VParser *p, VValue value, bool mutable) {
    if (!value.slice_view || p->unsafe || (!mutable && !value.writable)) return value;
    p->array_scope_used = true;
    return copy_array_value(p, value, p->array_scope, V_RECORD_CLONE);
}

static VValue snapshot_fixed_array(VParser *p, VValue value) {
    if (!array_type(value.type)) return value;
    VArrayType array = array_of(value.type);
    if (!array.length) return value;
    if (array_type(array.element)) {
        p->array_scope_used = true;
        return copy_array_value(p, value, p->array_scope, V_RECORD_CLONE);
    }
    VValue copy = reserve_array_literal(p, value.type, array.length);
    store_field(p, (VValue){.type = VT_POINTER, .wire = array_data(p, copy)},
                &(VField){.type = value.type, .inline_array = true}, value);
    return copy;
}

static VValue field_equality(VParser *p, VValue lhs, VValue rhs, int at);
static VValue map_key_equality(VParser *p, VValue lhs, VValue rhs, int at);
static VValue array_equality(VParser *p, VValue lhs, VValue rhs, int at);

static VValue array_search_index(VParser *p, VValue value, VValue list, bool reverse, bool map_keys, int at) {
    uint16_t found = slot(p), index = slot(p);
    uint32_t head = label(p), hit = label(p), end = label(p);
    VValue missing = constant(p, VT_INT, -1), zero = constant(p, VT_INT, 0);
    write_slot(p, found, missing);
    VValue length = array_length(p, list);
    write_slot(p, index, reverse ? int_op(p, OP_ADD, length, missing) : zero);
    mark(p, head);
    VValue i = read_slot(p, VT_INT, index);
    VValue available = reverse ? compare(p, CC_GE, i, zero) : compare(p, CC_LT, i, length);
    branch(p, OP_BRZ, available.wire, end);
    VValue item = load_element(p, list, i);
    VValue equal = map_keys ? map_key_equality(p, value, item, at) : field_equality(p, value, item, at);
    branch(p, OP_BRNZ, equal.wire, hit);
    write_slot(p, index, int_op(p, OP_ADD, i, reverse ? missing : constant(p, VT_INT, 1)));
    jump(p, head);
    mark(p, hit);
    write_slot(p, found, i);
    mark(p, end);
    return read_slot(p, VT_INT, found);
}

static VValue array_index_of(VParser *p, VValue value, VValue list) {
    return array_search_index(p, value, list, false, false, line(p));
}

static VValue map_key_index(VParser *p, VValue value, VValue keys) {
    return array_search_index(p, value, keys, false, true, line(p));
}

static VValue array_search_method(VParser *p, VValue array, VToken name) {
    VType element = array_of(array.type).element;
    VValue item = coerce(p, element, typed_expression(p, 1, element), name.line, false);
    expect(p, ')', "')' after array search argument");
    bool reverse = cf_str_eq(name.text, CF_STR_LIT("last_index"));
    VValue index = array_search_index(p, item, array, reverse, false, name.line);
    if (cf_str_eq(name.text, CF_STR_LIT("contains")))
        return compare(p, CC_GE, index, constant(p, VT_INT, 0));
    return index;
}

static VValue parse_cast(VParser *p, VToken name, VType type);

static VArrayInitializer scan_array_initializer(VParser *p) {
    VArrayInitializer init = {.expression = p->lex};
    for (int kind; (kind = token(p).kind) && kind != ',' && kind != '}';) {
        if (kind == '(' || kind == '[' || kind == '{') {
            if (!v_skip_group(&p->lex, kind))
                cf_die(line(p), "V: unterminated array initializer");
        } else {
            if (kind == V_NAME && peek(p) == ':') break;
            v_advance(&p->lex);
        }
    }
    init.end = token(p).text.ptr;
    return init;
}

static VValue sized_array_literal(VParser *p, VType type) {
    int at = expect(p, '{', "'{' after array type").line;
    uint32_t fixed = array_of(type).length;
    if (take(p, '}')) return default_value(p, type);
    VArrayInitializer init = {0};
    VValue length = {0}, capacity = {0};
    do {
        VToken field = expect(p, V_NAME, "len, cap, or init in array constructor");
        expect(p, ':', "':' after array constructor field");
        if (cf_str_eq(field.text, CF_STR_LIT("init"))) {
            if (init.expression.token.kind) cf_die(field.line, "V: duplicate array init field");
            init = scan_array_initializer(p);
        } else {
            VValue *size;
            if (fixed) cf_die(field.line, "V: fixed array constructors only accept init");
            if (cf_str_eq(field.text, CF_STR_LIT("len"))) size = &length;
            else if (cf_str_eq(field.text, CF_STR_LIT("cap"))) size = &capacity;
            else cf_die(field.line, "V: expected len, cap, or init in array constructor");
            if (size->type) cf_die(field.line, "V: duplicate array size field '%.*s'", CF_STR_FMT(field.text));
            *size = expression(p, 1);
            size->type = numeric_base(size->type);
            *size = coerce(p, VT_INT, *size, field.line, false);
            guard_or_panic(p, compare(p, CC_LE, *size, constant(p, VT_INT, INT32_MAX)).wire, "array capacity is too large");
            guard_or_panic(p, compare(p, CC_GE, *size, constant(p, VT_INT, 0)).wire, "negative array length or capacity");
        }
        if (!take(p, ',') && kind(p) != '}' && line(p) == field.line)
            cf_die(line(p), "V: expected ',' or '}' after array constructor field");
    } while (!take(p, '}'));
    if (fixed) {
        VValue array = reserve_array_literal(p, type, fixed);
        fill_array(p, array, (VValue){0}, &init);
        return array;
    }
    bool initialize = length.type != VT_VOID;
    const VArrayInitializer *element = init.expression.token.kind ? &init : NULL;
    if (element && !initialize) cf_die(at, "V: array init requires len");
    if (!initialize) length = constant(p, VT_INT, 0);
    if (!capacity.type) {
        capacity = length;
    } else if (initialize) {
        uint16_t enough = compare(p, CC_GE, capacity, length).wire;
        capacity.wire = emit(p, OP_MUX, FLAG_PURE, 0, capacity.wire, length.wire, enough, 0);
    }
    VValue array = allocate_array(p, type, length, capacity, p->array_scope);
    p->array_scope_used = true;
    if (initialize) fill_array(p, array, (VValue){0}, element);
    array.fresh_array = true;
    return array;
}

static VValue scalar_reference_copy(VParser *p, VValue value, VType type, int at);

/* An array element or a call argument can outlive a struct update
 * expression. Keep the payload and every intermediate pointer cell. */
static VValue retain_record_reference(VParser *p, VType type, VValue value, int at) {
    if (!pointer_type(type) || !record_type(value.type) || option_type(value.type)) return value;
    const VPointerType *pointer = &pointer_types.data[underlying(type) - VT_POINTER_BASE];
    if (!record_type(pointer->target)) return value;
    if (pointer->depth > 1) {
        VType pointee = pointer->pointee;
        VValue inner = retain_record_reference(p, pointee, value, at);
        if (inner.type != pointee) return value;
        return scalar_reference_copy(p, inner, type, at);
    }
    if (underlying(pointer->target) != underlying(value.type)) {
        if (!interface_type(pointer->target)) return value;
        return coerce(p, type, value, at, false);
    }
    if (!value.stable_record) value = retain_record_storage(p, value, at);
    value.type = type;
    return value;
}

static void collect_array_item(VParser *p, VValue value, VType element, int at) {
    value = retain_record_reference(p, element, value, at);
    value = snapshot_array_value(p, coerce(p, element, value, at, false));
    /* A later expression can call a function that changes a mutable record. */
    if (record_type(value.type) && value.writable) value = snapshot_record(p, value);
    VValue *data = V_RESERVE(array_items, array_items.count + 1, at, "V: cannot collect array elements");
    data[array_items.count++] = value;
}

static VValue finish_array_items(VParser *p, VType type, size_t base) {
    size_t count = array_items.count - base;
    if (count > UINT32_MAX) cf_die(line(p), "V: array literal is too large");
    VValue array = count ? reserve_array_literal(p, type, (uint32_t)count) : empty_array(p, type);
    for (uint32_t i = 0; i < count; i++) store_array_literal_element(p, array, i, array_items.data[base + i]);
    array_items.count = base;
    return array;
}

static void extend_array_range(VParser *p, VValue array, VValue source, VValue count,
                               VValue owner, uint16_t owns_data, VValue index, VRecordOperation operation);
static void extend_array(VParser *p, VValue array, VValue item, VValue owner, uint16_t owns_data,
                         bool prepend, int at);

static VValue start_spread_literal(VParser *p, VType type, size_t base, VValue extra, int at) {
    size_t count = array_items.count - base;
    if (count > INT32_MAX) cf_die(at, "V: array literal is too large");
    VValue available = constant(p, VT_INT, INT32_MAX - (int64_t)count);
    guard_or_panic(p, compare(p, CC_LE, extra, available).wire, "V array literal is too large");
    VValue length = constant(p, VT_INT, count);
    VValue array = allocate_array(p, type, length, int_op(p, OP_ADD, length, extra), p->array_scope);
    p->array_scope_used = true;
    for (uint32_t i = 0; i < count; i++) store_array_literal_element(p, array, i, array_items.data[base + i]);
    array_items.count = base;
    return array;
}

static uint32_t fixed_array_length(VParser *p);

/* Parse nested rows against their declared shape. A [..] dimension is
 * inferred once, so subsequent rows must have the same length. */
static VValue fixed_literal_rows(VParser *p, VType element, uint32_t *lengths, unsigned depth) {
    int at = expect(p, '[', "'[' before fixed array items").line;
    size_t base = array_items.count;
    while (kind(p) != ']') {
        int item_line = line(p);
        VValue item;
        if (depth > 1 && kind(p) == '[') {
            enter(p);
            item = fixed_literal_rows(p, element, lengths + 1, depth - 1);
            p->depth--;
        } else {
            VType expected = element;
            for (unsigned i = depth; i > 1; i--)
                expected = array_tag(expected, lengths[i - 1], at);
            item = typed_expression(p, 1, expected);
        }
        VType row = item.type;
        for (unsigned i = 1; i < depth; i++) {
            if (!array_type(row) || !array_of(row).length)
                cf_die(item_line, "V: expected a fixed array row");
            if (!lengths[i]) lengths[i] = array_of(row).length;
            row = array_of(row).element;
        }
        VType expected = element;
        for (unsigned i = depth; i > 1; i--) expected = array_tag(expected, lengths[i - 1], at);
        collect_array_item(p, item, expected, item_line);
        take(p, ',');
    }
    v_advance(&p->lex);
    size_t count = array_items.count - base;
    if (!count || count > INT32_MAX || (lengths[0] && lengths[0] != count))
        cf_die(at, "V: wrong number of elements in fixed array literal");
    lengths[0] = (uint32_t)count;
    while (depth) element = array_tag(element, lengths[--depth], at);
    return finish_array_items(p, element, base);
}

static VValue array_literal(VParser *p, VType expected) {
    if (peek(p) == ']' || fixed_array_type_followed_by(p->lex, '{') ||
        fixed_array_type_followed_by(p->lex, '(')) {
        VToken start = token(p);
        VType type = parse_type(p);
        if (take(p, '(')) return parse_cast(p, start, type);
        if (expected && type == underlying(expected)) type = expected;
        return sized_array_literal(p, type);
    }
    if (fixed_array_type_followed_by(p->lex, '[')) {
        uint32_t lengths[V_MAX_DEPTH];
        unsigned depth = 0;
        while (take(p, '[')) {
            if (depth == V_MAX_DEPTH) cf_die(line(p), "V: too many fixed array dimensions");
            lengths[depth++] = take(p, V_RANGE) ? 0 : fixed_array_length(p);
            expect(p, ']', "']' after fixed array dimension");
        }
        VType element = parse_type(p);
        return fixed_literal_rows(p, element, lengths, depth);
    }
    int at = line(p);
    expect(p, '[', "'['");
    size_t base = array_items.count;
    VType element = expected ? array_of(expected).element : VT_VOID;
    VValue spread_array = {0};
    do {
        if (!kind(p)) cf_die(at, "V: unterminated array literal");
        int element_line = line(p);
        if (take(p, V_INCLUSIVE)) {
            VValue source = expression(p, 1);
            if (!array_type(source.type)) cf_die(element_line, "V: array spread requires an array");
            VType member = array_of(source.type).element;
            if (!element) element = member;
            if (underlying(member) != underlying(element))
                cf_die(element_line, "V: spread elements must have type '%s'", type_name(element));
            VValue count = array_length(p, source);
            if (!spread_array.type) {
                VType type = array_tag(element, 0, at);
                if (expected && type == underlying(expected)) type = expected;
                spread_array = start_spread_literal(p, type, base, count, at);
            }
            VValue data = {.type = VT_POINTER, .wire = array_data(p, source)};
            extend_array_range(p, spread_array, data, count, p->array_scope, WIRE_NONE, (VValue){0}, V_RECORD_CLONE);
        } else {
            VType hint = !element && kind(p) == '.' ? p->expected_enum : element;
            VValue value = typed_expression(p, 1, hint);
            if (!element) element = value.type;
            if (spread_array.type) extend_array(p, spread_array, value, p->array_scope, WIRE_NONE, false, element_line);
            else collect_array_item(p, value, element, element_line);
        }
        take(p, ',');
    } while (kind(p) != ']');
    expect(p, ']', "']'");
    if (spread_array.type) {
        if (kind(p) == '!') cf_die(at, "V: a fixed array literal cannot contain a spread");
        return spread_array;
    }
    size_t count = array_items.count - base;
    if (count > UINT32_MAX) cf_die(at, "V: array literal is too large");
    bool fixed = take(p, '!');
    if (!fixed && kind(p) == '.') {
        VLexer after = p->lex;
        v_advance(&after);
        if (cf_str_eq(after.token.text, CF_STR_LIT("to_fixed_size"))) {
            p->lex = after;
            v_advance(&p->lex);
            expect(p, '(', "'(' after to_fixed_size");
            expect(p, ')', "')' after to_fixed_size");
            fixed = true;
        }
    }
    fixed = fixed || (expected && array_of(expected).length);
    VType type = array_tag(element, fixed ? (uint32_t)count : 0, at);
    if (expected && type == underlying(expected)) type = expected;
    return finish_array_items(p, type, base);
}

enum { V_ARM_INT = 1, V_ARM_FLOAT = 2, V_ARM_OTHER = 4 };

static VValue join_value(VParser *p, VJoin join) {
    if (join.pending_enum)
        cf_die(pending_enums.data[join.pending_enum - 1].member.line, "V: shorthand enum member needs a known enum type");
    if (join.type == VT_VOID) cf_die(line(p), "V: expression has no value-producing branch");
    if (join.none_label) {
        /* All concrete arms share the ordinary payload slot. Wrap that value
         * once, after its type is known, and skip the read on none paths. */
        uint32_t missing = join.none_label - 1, done = label(p);
        join.none_label = 0;
        VType type = option_type(join.type) ? join.type : option_tag(p, join.type, line(p));
        const VRecord *record = record_of(type);
        uint32_t offset = reserve_stack(p, record->size, record->alignment);
        VValue result = stack_record(p, type, offset);
        VValue payload = join_value(p, join);
        if (option_type(join.type)) copy_record(p, result, payload);
        else {
            store_field(p, result, &sum_tag_field, constant(p, VT_INT, 1));
            store_field(p, result, &record_of(type)->fields[0], payload);
        }
        jump(p, done);
        mark(p, missing);
        store_field(p, stack_record(p, type, offset), &sum_tag_field, constant(p, VT_INT, 0));
        mark(p, done);
        return stack_record(p, type, offset);
    }
    if (record_type(join.type)) {
        VValue result = stack_record(p, join.type, join.offset);
        result.sum_arms = join.sum_arms;
        /* Once every arm is known, promote mixed numeric matches before
         * exposing the selected payload to the destination sum. */
        if (join.sum_arms == (V_ARM_INT | V_ARM_FLOAT)) {
            const VRecord *sum = record_of(join.type);
            int integer = sum_variant_index(sum, VT_INT, (CfStr){0});
            int real = sum_variant_index(sum, VT_F64, (CfStr){0});
            if (integer >= 0 && real >= 0) {
                uint32_t done = label(p);
                VValue tag = load_field(p, result, &sum_tag_field);
                branch(p, OP_BRNZ, compare(p, CC_NE, tag, constant(p, VT_INT, integer)).wire, done);
                VValue number = load_field(p, result, &sum->fields[integer]);
                store_field(p, result, &sum->fields[real], coerce(p, VT_F64, number, line(p), false));
                store_field(p, result, &sum_tag_field, constant(p, VT_INT, real));
                mark(p, done);
                result.sum_arms = V_ARM_FLOAT;
            }
        }
        return result;
    }
    VValue value = read_slot(p, join.type, join.slot);
    value.writable = join.writable_array;
    if (join.type == VT_I32) value = normalize_register(p, value);
    if (join.buffer_slot) value.buffer_storage = read_slot(p, VT_POINTER, join.buffer_slot - 1).wire + 1;
    if (join.has_string_size) value.string_size = read_slot(p, VT_INT, join.string_size_slot - 1).wire + 1;
    return value;
}

static void store_join_value(VParser *p, VJoin *join, VValue value, int at) {
    if (sum_type(join->expected) && !option_type(join->expected)) {
        if (enum_type(value.type)) join->arm_enum = value.type;
        const VRecord *sum = record_of(join->expected);
        if (value.type == VT_INT && sum_variant_index(sum, VT_INT, value.numeric_spelling) < 0 &&
            sum_variant_index(sum, VT_F64, (CfStr){0}) >= 0)
            value = coerce(p, VT_F64, value, at, false);
        join->sum_arms |= value.type == VT_INT ? V_ARM_INT : value.type == VT_F64 ? V_ARM_FLOAT :
                          value.type == join->expected && value.sum_arms ? value.sum_arms : V_ARM_OTHER;
    }
    /* Leading integer literals share the integer slot with a later
     * explicitly sized signed arm. Only i32 needs narrowing at the join. */
    if (join->infer_branch_integer && !value.untyped_integer) {
        if (join->type == VT_INT && (value.type == VT_I32 || value.type == VT_I64 || value.type == VT_USIZE)) join->type = value.type;
        join->infer_branch_integer = false;
    }
    /* A leading unsafe { nil } reserves a pointer-sized slot. A later
     * branch supplies the concrete pointer or function type. */
    if (join->type == VT_NIL && (callback_type(value.type) || c_pointer(value.type)))
        join->type = value.type;
    if (join->type == VT_VOID) {
        while (join->pending_enum) {
            VPendingEnum entry = pending_enums.data[join->pending_enum - 1];
            if (!enum_type(value.type))
                cf_die(entry.member.line, "V: shorthand enum member needs an enum branch value");
            int64_t number = find_enum_member(value.type, entry.member);
            uint32_t immediate = cf_add_const(number);
            Node *node = &g_cf.nodes[entry.wire];
            node->imm = immediate;
            node->flags = FLAG_PURE | (number >= 0 ? FLAG_NONNEG : 0);
            join->pending_enum = entry.previous;
        }
        if ((join->expected == VT_USIZE && integer_width(value.type)) || floating(join->expected) ||
            variant_destination(join->expected) || interface_type(single_pointer_target(join->expected)) ||
            (record_type(join->expected) && underlying(single_pointer_target(value.type)) == underlying(join->expected)) ||
            (value.addressable_record && record_type(value.type) &&
             underlying(single_pointer_target(join->expected)) == underlying(value.type)) ||
            (value.iteration_address && pointer_type(join->expected)))
            value = coerce(p, join->expected, value, at, false);
        join->type = value.type;
        join->writable_array = array_type(value.type) && !array_of(value.type).length;
        if (record_type(value.type)) {
            const VRecord *record = record_of(value.type);
            join->offset = reserve_stack(p, record->size, record->alignment);
        } else {
            if (join->slot == WIRE_NONE) join->slot = typed_slot(p, value.type);
            if (byte_buffer_pointer(value.type) && has_runtime())
                join->buffer_slot = typed_slot(p, VT_POINTER) + 1;
            if (underlying(value.type) == VT_STRING) join->string_size_slot = typed_slot(p, VT_INT) + 1;
        }
    }
    join->writable_array &= value.writable;
    bool unsigned_arm = join->expected == VT_USIZE && join->type == VT_USIZE && value.type == VT_INT;
    value = snapshot_array_value(p, coerce(p, join->type, value, at, unsigned_arm));
    if (array_type(value.type) && array_of(value.type).length) {
        value = transfer_array_value(p, value, p->array_scope);
        p->array_scope_used = true;
    }
    if (record_type(value.type)) copy_record(p, stack_record(p, value.type, join->offset), value);
    else write_slot(p, join->slot, value);
    if (join->buffer_slot) write_buffer_storage(p, join->buffer_slot, value);
    if (join->string_size_slot) {
        write_string_size(p, join->string_size_slot, value);
        join->has_string_size |= value.string_size != 0;
    }
}

/* A zero-capacity channel has a slot for a handoff to a waiting receiver. */
enum { V_CHANNEL_HEADER = 40 };
enum { V_CHANNEL_SUCCESS, V_CHANNEL_NOT_READY, V_CHANNEL_CLOSED };
static const VField channel_error = {.type = VT_ERROR, .offset = 32};
static const VField channel_closed = {.type = VT_BOOL, .offset = 4};
static const VField channel_cap = {.type = VT_INT, .packed_int = true, .offset = 8};
static const VField channel_len = {.type = VT_INT, .packed_int = true, .offset = 12};
static const VField channel_read = {.type = VT_INT, .packed_int = true, .offset = 16};
static const VField channel_write = {.type = VT_INT, .packed_int = true, .offset = 20};
static const VField channel_waiters = {.type = VT_INT, .packed_int = true, .offset = 24};

static VValue channel_slots(VParser *p, VValue cap) {
    VValue one = constant(p, VT_INT, 1);
    VValue buffered = compare(p, CC_GT, cap, constant(p, VT_INT, 0));
    return (VValue){.type = VT_INT, .wire = emit(p, OP_MUX, FLAG_PURE, 0, cap.wire, one.wire, buffered.wire, 0)};
}

static VValue new_channel(VParser *p, VType type, VValue cap, int at) {
    cap = coerce(p, VT_INT, cap, at, false);
    VValue valid = compare(p, CC_GE, cap, constant(p, VT_INT, 0));
    guard_or_panic(p, valid.wire, "negative channel capacity");
    guard_or_panic(p, compare(p, CC_LE, cap, constant(p, VT_INT, INT32_MAX)).wire, "channel capacity is too large");
    VType element = channel_of(type)->element;
    VValue slots = channel_slots(p, cap);
    VValue bytes = {.type = VT_USIZE, .wire = op(p, OP_MUL, slots.wire,
                                               constant(p, VT_USIZE, element_stride(element)).wire)};
    uint32_t alignment = storage_alignment(element);
    VValue size = int_op(p, OP_ADD, bytes, constant(p, VT_USIZE, align_size(V_CHANNEL_HEADER, alignment)));
    VValue channel = allocate_application(p, size, alignment, "channels", at);
    VValue args[] = {channel, constant(p, VT_INT, 0), constant(p, VT_USIZE, V_CHANNEL_HEADER)};
    native_call(p, "memset", VT_POINTER, args, 3, 3);
    store_field(p, channel, &channel_cap, cap);
    channel.type = type;
    return channel;
}

static void channel_pause(VParser *p) {
    native_call(p, cf_target_windows() ? "SwitchToThread" : "sched_yield", VT_INT, NULL, 0, 0);
}

static uint16_t exchange_lock_word(VParser *p, VValue address) {
    VValue one = constant(p, VT_INT, 1);
    return emit(p, OP_ATOMIC_RMW, 0, MEM_U32, address.wire, one.wire, WIRE_NONE,
                ATOMIC_ACQUIRE | (ATOMIC_RMW_EXCHANGE << ATOMIC_ORDER_BITS));
}

static void lock_word(VParser *p, VValue address) {
    uint32_t retry = label(p), acquired = label(p);
    mark(p, retry);
    branch(p, OP_BRZ, exchange_lock_word(p, address), acquired);
    channel_pause(p);
    jump(p, retry);
    mark(p, acquired);
}

static void unlock_word(VParser *p, VValue address) {
    VValue zero = constant(p, VT_INT, 0);
    emit(p, OP_ATOMIC_ST, 0, MEM_U32, address.wire, zero.wire, WIRE_NONE, ATOMIC_RELEASE);
}

static void channel_add(VParser *p, VValue channel, const VField *field, int delta) {
    VValue value = load_field(p, channel, field);
    store_field(p, channel, field, int_op(p, OP_ADD, value, constant(p, VT_INT, delta)));
}

static VValue channel_element_slot(VParser *p, VValue channel, const VField *cursor, VType element) {
    VValue index = load_field(p, channel, cursor);
    VValue count = channel_slots(p, load_field(p, channel, &channel_cap));
    VValue next = int_op(p, OP_ADD, index, constant(p, VT_INT, 1));
    store_field(p, channel, cursor, int_op(p, OP_SMOD, next, count));
    VValue data = record_at(p, channel, VT_POINTER, align_size(V_CHANNEL_HEADER, storage_alignment(element)));
    data.wire = offset_elements(p, data.wire, index, element);
    return data;
}

static VValue channel_has_space(VParser *p, VValue channel) {
    VValue zero = constant(p, VT_INT, 0);
    VValue cap = load_field(p, channel, &channel_cap);
    VValue queued = load_field(p, channel, &channel_len);
    VValue space = compare(p, CC_LT, queued, channel_slots(p, cap));
    VValue buffered = compare(p, CC_GT, cap, zero);
    VValue waiting = compare(p, CC_GT, load_field(p, channel, &channel_waiters), zero);
    uint16_t receiver = op(p, OP_OR, buffered.wire, waiting.wire);
    return (VValue){.type = VT_BOOL, .wire = op(p, OP_AND, space.wire, receiver)};
}

static void channel_enqueue(VParser *p, VValue channel, VValue item) {
    VValue dest = channel_element_slot(p, channel, &channel_write, item.type);
    store_field(p, dest, &(VField){.type = item.type}, item);
    channel_add(p, channel, &channel_len, 1);
}

static void send_channel(VParser *p, VValue channel, VValue item) {
    uint32_t retry = label(p), ready = label(p);
    mark(p, retry);
    lock_word(p, channel);
    VValue closed = load_field(p, channel, &channel_closed);
    guard_or_panic(p, compare(p, CC_EQ, closed, constant(p, VT_BOOL, 0)).wire, "send on a closed channel");
    branch(p, OP_BRNZ, channel_has_space(p, channel).wire, ready);
    unlock_word(p, channel);
    channel_pause(p);
    jump(p, retry);
    mark(p, ready);
    channel_enqueue(p, channel, item);
    unlock_word(p, channel);
}

static VValue monotonic_ns(VParser *p) {
    if (cf_target_windows()) {
        VValue ticks = native_call(p, "GetTickCount64", VT_I64, NULL, 0, 0);
        return int_op(p, OP_MUL, ticks, constant(p, VT_I64, 1000000));
    }
    VValue ts = stack_value(p, VT_POINTER, reserve_stack(p, 16, 8));
    VValue args[] = {constant(p, VT_INT, cf_target_darwin() ? 6 : 1), ts};
    VValue status = native_call(p, "clock_gettime", VT_INT, args, 2, 2);
    guard_or_panic(p, compare(p, CC_EQ, status, constant(p, VT_INT, 0)).wire, "cannot read monotonic clock");
    VValue sec = load_field(p, ts, &(VField){.type = VT_I64});
    VValue ns = load_field(p, ts, &(VField){.type = VT_I64, .offset = 8});
    return int_op(p, OP_ADD, int_op(p, OP_MUL, sec, constant(p, VT_I64, 1000000000)), ns);
}

static VValue timeout_expired(VParser *p, VValue start, VValue duration) {
    VValue elapsed = int_op(p, OP_SUB, monotonic_ns(p), start);
    return compare(p, CC_GE, elapsed, duration);
}

static VValue receive_channel(VParser *p, VValue channel, bool optional, int at,
                              VValue duration, uint32_t timeout) {
    if (!channel_type(channel.type)) cf_die(at, "V: receive requires a channel");
    VType element = channel_of(channel.type)->element;
    VType option = optional ? option_tag(p, element, at) : VT_VOID;
    uint32_t retry = label(p), ready = label(p), closed = label(p), done = label(p);
    VValue start = duration.type ? monotonic_ns(p) : (VValue){0};
    lock_word(p, channel);
    channel_add(p, channel, &channel_waiters, 1);
    mark(p, retry);
    branch(p, OP_BRNZ, load_field(p, channel, &channel_len).wire, ready);
    branch(p, OP_BRNZ, load_field(p, channel, &channel_closed).wire, closed);
    if (duration.type) {
        /* Withdraw under the channel lock, so a racing sender cannot
         * complete a rendezvous after the timeout wins. */
        uint32_t waiting = label(p);
        branch(p, OP_BRZ, timeout_expired(p, start, duration).wire, waiting);
        channel_add(p, channel, &channel_waiters, -1);
        unlock_word(p, channel);
        jump(p, timeout);
        mark(p, waiting);
    }
    unlock_word(p, channel);
    channel_pause(p);
    lock_word(p, channel);
    jump(p, retry);
    mark(p, ready);
    VValue source = channel_element_slot(p, channel, &channel_read, element);
    VValue item = load_field(p, source, &(VField){.type = element});
    VJoin join = {.slot = WIRE_NONE};
    store_join_value(p, &join, optional ? pack_option(p, option, item, at) : item, at);
    channel_add(p, channel, &channel_len, -1);
    channel_add(p, channel, &channel_waiters, -1);
    unlock_word(p, channel);
    jump(p, done);
    mark(p, closed);
    channel_add(p, channel, &channel_waiters, -1);
    unlock_word(p, channel);
    VValue empty = optional ? pack_option(p, option, (VValue){.type = VT_NONE}, at) : default_value(p, element);
    store_join_value(p, &join, empty, at);
    mark(p, done);
    return join_value(p, join);
}

static VValue try_channel_operation(VParser *p, VValue channel, VValue item, VJoin *receive, bool skip_closed, bool blocking_select, int at) {
    bool send = !receive;
    uint16_t status = typed_slot(p, channel_state_type);
    uint32_t ready = label(p), closed = label(p), unlock = label(p), done = label(p);
    write_slot(p, status, constant(p, channel_state_type, V_CHANNEL_NOT_READY));
    branch(p, OP_BRNZ, exchange_lock_word(p, channel), done);
    VValue is_closed = load_field(p, channel, &channel_closed);
    if (send || skip_closed) branch(p, OP_BRNZ, is_closed.wire, closed);
    VValue available = send ? channel_has_space(p, channel) : load_field(p, channel, &channel_len);
    branch(p, OP_BRNZ, available.wire, ready);
    if (!send && !skip_closed) branch(p, OP_BRNZ, is_closed.wire, closed);
    if (!send && blocking_select) {
        /* Offer one unbuffered rendezvous at a time. Withdraw the offer
         * under the lock before moving on, consuming any accepted send. */
        branch(p, OP_BRNZ, load_field(p, channel, &channel_cap).wire, unlock);
        channel_add(p, channel, &channel_waiters, 1);
        unlock_word(p, channel);
        channel_pause(p);
        lock_word(p, channel);
        channel_add(p, channel, &channel_waiters, -1);
        branch(p, OP_BRNZ, load_field(p, channel, &channel_len).wire, ready);
        branch(p, OP_BRNZ, load_field(p, channel, &channel_closed).wire, closed);
    }
    jump(p, unlock);
    mark(p, closed);
    write_slot(p, status, constant(p, channel_state_type, V_CHANNEL_CLOSED));
    jump(p, unlock);
    mark(p, ready);
    if (send) {
        if (borrows_array(item.type)) item = copy_array_value(p, item, application_allocations(p, at), V_RECORD_SHARE);
        channel_enqueue(p, channel, item);
    } else {
        VType element = channel_of(channel.type)->element;
        VValue source = channel_element_slot(p, channel, &channel_read, element);
        store_join_value(p, receive, load_field(p, source, &(VField){.type = element}), at);
        channel_add(p, channel, &channel_len, -1);
    }
    write_slot(p, status, constant(p, channel_state_type, V_CHANNEL_SUCCESS));
    mark(p, unlock);
    unlock_word(p, channel);
    mark(p, done);
    return read_slot(p, channel_state_type, status);
}

static int field_index(const VRecord *record, CfStr name) {
    if (record->is_sum) return -1;
    for (uint32_t i = 0; i < record->field_count; i++)
        if (cf_str_eq(name, record->fields[i].name)) return (int)i;
    return -1;
}

static const VRecord *select_field(const VRecord *record, VToken name, VField *field) {
    if (record->is_map) return NULL;
    int direct = field_index(record, name.text);
    if (direct >= 0) {
        if (record->is_interface && !record->fields[direct].interface_field) return NULL;
        *field = record->fields[direct];
        return record;
    }
    if (record->is_sum || record->is_interface) return NULL;
    const VRecord *owner = NULL;
    for (uint32_t i = 0; i < record->field_count; i++) {
        const VField *embedded = &record->fields[i];
        if (!embedded->embedded) continue;
        VField promoted;
        const VRecord *origin = select_field(record_of(embedded->type), name, &promoted);
        if (!origin) continue;
        if (owner) cf_die(name.line, "V: ambiguous embedded field '%.*s'", CF_STR_FMT(name.text));
        owner = origin;
        promoted.offset += embedded->offset;
        *field = promoted;
    }
    return owner;
}

static void resolve_interface_field(VParser *p, VValue *base, VField *field) {
    if (!field->interface_field) return;
    VField slot = interface_field_slot(field);
    base->wire = load_field(p, *base, &slot).wire;
    guard_or_panic(p, base->wire, "empty interface field access");
    field->offset = 0;
    field->interface_field = false;
}

static VValue read_selected_field(VParser *p, VValue base, VField field) {
    if (!field.interface_field) return load_field(p, base, &field);
    /* A typed nil receiver supplies default field values. Reading a slot
     * must not dereference it until we know the receiver is present. */
    VField slot = interface_field_slot(&field);
    VValue address = load_field(p, base, &slot);
    address.writable = base.writable;
    field.offset = 0;
    field.interface_field = false;
    uint16_t result = typed_slot(p, field.type);
    uint32_t empty = label(p), done = label(p);
    branch(p, OP_BRZ, address.wire, empty);
    write_slot(p, result, load_field(p, address, &field));
    jump(p, done);
    mark(p, empty);
    write_slot(p, result, default_value(p, field.type));
    mark(p, done);
    VValue value = read_slot(p, field.type, result);
    value.writable = base.writable && field.mutable;
    if (option_type(field.type)) value.option_address = address.wire + 1;
    if (field.array_binding && value.writable) value.array_binding = address.wire + 1;
    return value;
}

static bool common_sum_field(const VRecord *sum, VToken name, VField *field, bool *uniform, unsigned depth) {
    if (!sum->field_count || depth == V_MAX_DEPTH) return false;
    for (uint32_t i = 0; i < sum->field_count; i++) {
        VType type = sum->fields[i].type;
        if (record_type(single_pointer_target(type))) type = single_pointer_target(type);
        if (!record_type(type) || interface_type(type)) return false;
        const VRecord *variant = record_of(type);
        VField current;
        if (sum_type(type)) {
            if (!common_sum_field(variant, name, &current, uniform, depth + 1)) return false;
        } else if (!select_field(variant, name, &current)) {
            return false;
        }
        if (!i) {
            *field = current;
        } else {
            if (field->type != current.type) return false;
            *uniform &= field->array_binding == current.array_binding && field->inline_array == current.inline_array;
        }
    }
    field->offset = 0;
    field->mutable = true;
    return true;
}

/* Generic bodies resolve members of their type parameters when the
 * caller supplies a concrete type, including a reference to that type. */
static bool generic_member_access(const VParser *p, VType type) {
    if (!p->bindings) return false;
    const VTypeBindings *bindings = &type_bindings.data[p->bindings - 1];
    for (uint8_t i = 0; i < bindings->params.count; i++) {
        VType actual = bindings->types[i];
        if (actual == type || single_pointer_target(actual) == type) return true;
    }
    return false;
}

static void check_field_access(VParser *p, const VRecord *record, const VField *field, int at) {
    if (!field->public && record->module != current_module(p) && !generic_member_access(p, record->type))
        cf_die(at, "V: field '%.*s' of '%s' is private", CF_STR_FMT(field->name), record->name);
}

static bool check_reflected_field_access(VParser *p, const VRecord *record, const VField *field,
                                         const VField *reflected, int at) {
    if (reflected) {
        int index = field_index(record, field->name);
        if (index >= 0 && reflected == &record->fields[index]) return true;
    }
    check_field_access(p, record, field, at);
    return false;
}

static void lower_sum_field(VParser *p, VValue base, VToken name, uint16_t address, VJoin *join) {
    VType target = single_pointer_target(base.type);
    if (record_type(target)) {
        guard_or_panic(p, base.wire, "cannot dereference a nil sum variant");
        base.type = target;
    }
    const VRecord *record = record_of(base.type);
    if (!sum_type(base.type)) {
        VField field;
        const VRecord *owner = select_field(record, name, &field);
        check_field_access(p, owner, &field, name.line);
        if (join) store_join_value(p, join, load_field(p, base, &field), name.line);
        else write_slot(p, address, record_at(p, base, VT_POINTER, field.offset));
        return;
    }
    VValue tag = load_field(p, base, &sum_tag_field);
    uint32_t done = label(p);
    for (uint32_t i = 0; i < record->field_count; i++) {
        uint32_t next = label(p);
        VValue selected = compare(p, CC_EQ, tag, constant(p, VT_INT, i));
        branch(p, OP_BRZ, selected.wire, next);
        lower_sum_field(p, load_field(p, base, &record->fields[i]), name, address, join);
        jump(p, done);
        mark(p, next);
    }
    failure_exit(p, "V panic: ", string_constant(p, "invalid sum type tag"));
    emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    mark(p, done);
}

static VValue sum_field_address(VParser *p, VValue base, VToken member) {
    uint16_t address = typed_slot(p, VT_POINTER);
    lower_sum_field(p, base, member, address, NULL);
    VValue result = read_slot(p, VT_POINTER, address);
    result.writable = base.writable;
    result.element_owner = base.element_owner;
    return result;
}

/* A call result or indexed sum can select a field unique to one variant.
 * Keep the original storage so writes to array elements persist. */
static int unique_sum_field(const VRecord *sum, VToken name, VField *field) {
    int match = -1;
    for (uint32_t i = 0; i < sum->field_count; i++) {
        VType type = sum->fields[i].type;
        if (!record_type(type) || sum_type(type) || interface_type(type)) continue;
        VField current;
        if (!select_field(record_of(type), name, &current)) continue;
        if (match >= 0) return -1;
        match = (int)i;
        *field = current;
    }
    return match;
}

static VValue temporary_sum_receiver(VParser *p, VValue base) {
    if (!sum_type(base.type) || kind(p) != '.') return base;
    VLexer after = p->lex;
    v_advance(&after);
    VToken name = after.token;
    v_advance(&after);
    if (!word_token(name) || after.token.kind == '(') return base;
    const VRecord *sum = record_of(base.type);
    VField field;
    bool uniform = true;
    if (common_sum_field(sum, name, &field, &uniform, 0)) return base;
    int match = unique_sum_field(sum, name, &field);
    if (match < 0) return base;
    VValue tag = load_field(p, base, &sum_tag_field);
    guard_or_panic(p, compare(p, CC_EQ, tag, constant(p, VT_INT, match)).wire, "wrong variant for selected sum field");
    VValue value = load_field(p, base, &sum->fields[match]);
    value.writable = base.writable;
    return value;
}

static VValue sum_field_value(VParser *p, VValue base, VToken member, VField field, bool uniform) {
    if (uniform) return load_field(p, sum_field_address(p, base, member), &field);
    VJoin join = {.slot = WIRE_NONE};
    lower_sum_field(p, base, member, WIRE_NONE, &join);
    return join_value(p, join);
}

static bool comptime_struct_type(VType type);
static VValue record_init(VParser *p, VRecord *record, int end, int opening_line);
static void layout_record(VParser *p, VRecord *record);

static VValue initialize_field_default(VParser *p, const VRecord *owner, const VField *field) {
    VLexer after = p->lex;
    uint16_t file = p->file, bindings = p->bindings;
    int local = p->local;
    bool unsafe = p->unsafe, direct = p->direct_array_access;
    const char *path = g_cf.diagnostic_file;
    size_t index = field->default_expression - 1;
    p->lex = field_defaults.data[index].expression;
    p->file = owner->file;
    p->bindings = owner->bindings;
    p->local = -1;
    p->unsafe = p->direct_array_access = false;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    enter(p);
    int at = line(p);
    VValue value;
    if (callback_type(field->type) && take(p, V_FN)) {
        uint16_t id = field_defaults.data[index].function;
        if (id == WIRE_NONE) {
            id = register_function_literal(p, at, VT_VOID);
            field_defaults.data[index].function = id;
        }
        value = coerce(p, field->type, function_reference(p, id, (VToken){functions[id].name, V_FN, at}),
                       at, false);
    } else if (map_type(field->type) && kind(p) == '{') {
        value = map_literal(p, field->type);
    } else if (take(p, '{')) {
        value = record_init(p, record_of(field->type), '}', at);
    } else if (array_type(field->type) && kind(p) == '[') {
        value = coerce(p, field->type, array_literal(p, field->type), at, false);
    } else {
        value = coerce(p, field->type, typed_expression(p, 1, field->type), at, false);
    }
    p->depth--;
    g_cf.diagnostic_file = path;
    p->unsafe = unsafe;
    p->direct_array_access = direct;
    p->local = local;
    p->bindings = bindings;
    p->file = file;
    p->lex = after;
    return value;
}

static void check_omitted_field(const VRecord *record, const VField *field, bool references, int at) {
    if (field->required)
        cf_die(at, "V: field '%s.%.*s' must be initialized", record->name, CF_STR_FMT(field->name));
    if (references && field->reference && !field->has_default && !field->default_expression)
        cf_die(at, "V: reference field '%s.%.*s' must be initialized", record->name, CF_STR_FMT(field->name));
}

static void check_required_fields(VParser *p, VType type, size_t initialized, bool references, int at) {
    if (array_type(type)) {
        VArrayType array = array_of(type);
        if (array.length) check_required_fields(p, array.element, SIZE_MAX, false, at);
        return;
    }
    if (!record_type(type) || option_type(type)) return;
    const VRecord *record = record_of(type);
    if (record->is_union) return;
    enter(p);
    uint32_t count = record->is_sum ? 1 : record->field_count;
    for (uint32_t i = 0; i < count; i++) {
        if (initialized != SIZE_MAX && initialized_fields.data[initialized + i]) continue;
        const VField *field = &record->fields[i];
        check_omitted_field(record, field, references && !translated_file(p), at);
        if (!field->default_expression)
            check_required_fields(p, field->type, SIZE_MAX, references && !record->is_sum, at);
    }
    p->depth--;
}

static void check_literal_fields(VParser *p, const VRecord *record, size_t initialized, int at) {
    /* V allows implicit reference defaults in parameterized literals such as Box[&int]{}. */
    check_required_fields(p, record->type, initialized, !record->generic, at);
}

static void initialize_field(VParser *p, const VRecord *record, VValue value, const VField *field) {
    VValue initial;
    if (field->default_expression) initial = initialize_field_default(p, record, field);
    else if (field->has_default) initial = scalar_value(p, field->type, field->initial);
    else if (field->inline_array && !field->shared) {
        /* Initialize the inline data directly instead of building a second array on the stack. */
        fill_array(p, load_field(p, value, field), (VValue){0}, NULL);
        return;
    } else if (record->is_map && array_type(field->type)) {
        initial = new_array_binding(p, empty_array(p, field->type), p->array_scope);
    } else initial = default_value(p, field->type);
    store_field(p, value, field, initial);
}

static void initialize_fields(VParser *p, const VRecord *record, VValue value, size_t initialized) {
    for (uint32_t i = 0; i < record->field_count; i++) {
        if (initialized != SIZE_MAX && initialized_fields.data[initialized + i]) continue;
        initialize_field(p, record, value, &record->fields[i]);
    }
}

static void zero_record(VParser *p, const VRecord *record, VValue value) {
    value.type = VT_POINTER;
    VValue args[] = {value, constant(p, VT_INT, 0), constant(p, VT_USIZE, record->size)};
    native_call(p, "memset", VT_POINTER, args, 3, 3);
}

static VValue record_initializer_storage(VParser *p, VType type) {
    const VRecord *record = record_of(type);
    if (!record->heap || !has_runtime()) return new_record(p, type);
    /* A heap literal still needs temporary storage until its caller takes ownership. */
    p->array_scope_used = true;
    VValue value = allocate_linked(p, p->array_scope, constant(p, VT_USIZE, record->size),
                                   record->alignment, "cannot allocate V struct literal");
    value.type = type;
    return value;
}

static VValue default_value(VParser *p, VType type) {
    if (option_type(type)) return pack_option(p, type, (VValue){.type = VT_NONE}, line(p));
    if (channel_type(type)) return new_channel(p, type, constant(p, VT_INT, 0), line(p));
    if (interface_type(type)) {
        VValue value = new_record(p, type);
        zero_record(p, record_of(type), value);
        return value;
    }
    if (record_type(type)) {
        const VRecord *record = record_of(type);
        if (record->is_sum)
            return sum_value(p, type, default_value(p, record->fields[0].type), 0);
        VValue value = record_initializer_storage(p, type);
        enter(p);
        if (record->type == VT_ARRAY_VIEW || record->is_union || record->module == V_C_NAMESPACE || int128_type(type)) {
            zero_record(p, record, value);
            if (record->union_default)
                initialize_field(p, record, value, &record->fields[record->union_default - 1]);
        } else {
            initialize_fields(p, record, value, SIZE_MAX);
        }
        if (record->is_map) set_local_map_owner(p, value);
        p->depth--;
        return value;
    }
    if (array_type(type)) {
        VArrayType array = array_of(type);
        if (!array.length) return empty_array(p, type);
        enter(p);
        VValue value = reserve_array_literal(p, type, array.length);
        /* Channel handles and struct defaults must be created once per element. */
        fill_array(p, value, (VValue){0}, NULL);
        p->depth--;
        return value;
    }
    if (underlying(type) == VT_STRING) {
        VValue result = string_constant(p, "");
        result.type = type;
        return result;
    }
    if (enum_type(type))
        return constant(p, type, enum_default_value(type));
    return constant(p, type, 0);
}

static uint32_t literal_field_size(const VField *field) {
    if (field->shared) return 8;
    if (field->sized_string) return string_descriptor_size();
    if (record_type(field->type)) return record_of(field->type)->size;
    if (field->array_binding) return V_ARRAY_HEADER;
    if (field->inline_array) {
        VArrayType array = array_of(field->type);
        return array.length * element_stride(array.element);
    }
    return cf_type_size(abi_type(field->type));
}

static void record_literal_field(const VRecord *record, size_t first, const VField *field, int at) {
    uint32_t size = literal_field_size(field);
    for (size_t i = first; i < literal_fields.count; i++) {
        VLiteralField old = literal_fields.data[i];
        if (field->offset < old.offset + old.size && old.offset < field->offset + size)
            cf_die(at, "V: duplicate field in '%s' literal", record->name);
    }
    VLiteralField *data = V_RESERVE(literal_fields, literal_fields.count + 1, at, "V: cannot track initialized fields");
    data[literal_fields.count++] = (VLiteralField){field->offset, size, field->type};
}

static void complete_record_literal(VParser *p, const VRecord *record, VValue result,
                                    size_t first, uint32_t offset, bool references, int at) {
    if (record->is_union) {
        /* Any promoted member initializes the entire shared storage. */
        for (size_t j = first; j < literal_fields.count; j++) {
            uint32_t address = literal_fields.data[j].offset;
            if (address >= offset && address - offset < record->size) return;
        }
        zero_record(p, record, result);
        if (record->union_default)
            initialize_field(p, record, result, &record->fields[record->union_default - 1]);
        return;
    }
    enter(p);
    for (uint32_t i = 0; i < record->field_count; i++) {
        const VField *field = &record->fields[i];
        uint32_t address = offset + field->offset;
        bool initialized = false;
        for (size_t j = first; j < literal_fields.count; j++) {
            VLiteralField entry = literal_fields.data[j];
            if (entry.offset == address && entry.type == field->type) {
                initialized = true;
                break;
            }
        }
        if (initialized) continue;
        check_omitted_field(record, field, references && !translated_file(p), at);
        if (field->embedded) {
            VValue nested = record_at(p, result, field->type, field->offset);
            if (!field->default_expression) {
                complete_record_literal(p, record_of(field->type), nested, first, address, references, at);
                continue;
            }
            /* Preserve promoted overrides, including those several embeds deep.
             * The default expression can refer to an existing value, so patch a copy. */
            VValue defaults = initialize_field_default(p, record, field);
            VValue merged = snapshot_record(p, defaults);
            uint32_t size = record_of(field->type)->size;
            for (size_t j = first; j < literal_fields.count; j++) {
                VLiteralField entry = literal_fields.data[j];
                if (entry.offset < address || entry.offset >= address + size) continue;
                uint32_t relative = entry.offset - address;
                VValue from = record_at(p, nested, VT_POINTER, relative);
                VValue to = record_at(p, merged, VT_POINTER, relative);
                copy_bytes(p, to, from, entry.size);
            }
            copy_record(p, nested, merged);
        } else {
            if (!field->default_expression) check_required_fields(p, field->type, SIZE_MAX, references, at);
            initialize_field(p, record, result, field);
        }
    }
    p->depth--;
}

static VValue record_init(VParser *p, VRecord *record, int end, int opening_line) {
    layout_record(p, record);
    if (record->is_tuple || record->is_map || int128_type(record->type))
        cf_die(opening_line, "V: expected a struct type in literal");
    if (record->is_interface)
        cf_die(opening_line, "V: interface '%s' requires an implementing value", record->name);
    if (sum_type(record->type) && end == '}' && take(p, end))
        return default_value(p, record->type);
    if (record->is_sum)
        cf_die(opening_line, "V: sum type '%s' requires a variant value", record->name);
    if (end == '}' && record->noinit && record->module != current_module(p))
        cf_die(opening_line, "V: @[noinit] struct '%s' can only be initialized in its own module", record->name);
    VValue value = record_initializer_storage(p, record_tag(record));
    if (record->type == VT_ARRAY_VIEW || record->is_union || record->module == V_C_NAMESPACE)
        zero_record(p, record, value);
    if (kind(p) == end && record->union_default)
        initialize_field(p, record, value, &record->fields[record->union_default - 1]);
    VValue source = {0};
    bool spread = end == '}' && take(p, V_INCLUSIVE);
    if (spread) {
        if (record->is_union) cf_die(opening_line, "V: a union literal cannot copy a base value");
        int at = line(p);
        VValue base = expression(p, 1);
        VType target = single_pointer_target(base.type);
        if (record_type(target)) {
            guard_or_panic(p, base.wire, "nil struct spread");
            base.type = target;
        }
        if (comptime_struct_type(base.type) && underlying(base.type) != underlying(value.type))
            source = snapshot_record(p, base);
        else copy_record(p, value, coerce(p, value.type, base, at, false));
        if (!take(p, ',') && kind(p) != end && line(p) == at)
            cf_die(line(p), "V: expected ',' or '}' after struct base value");
    }
    bool named = spread || end == ')' || (word_token(token(p)) && peek(p) == ':');
    unsigned position = 0;
    bool embedded = record->field_count && record->fields[0].embedded;
    size_t initialized = embedded ? literal_fields.count : begin_field_set(record, opening_line);
    while (kind(p) != end) {
        if (record->is_union && !named)
            cf_die(line(p), "V: a union literal requires a named field");
        int at = line(p), index;
        VField field;
        const VRecord *owner = record;
        if (named) {
            VToken name = expect_member_name(p, "a field name");
            expect(p, ':', "':' after field name");
            index = field_index(record, name.text);
            if (index >= 0) field = record->fields[index];
            else {
                owner = select_field(record, name, &field);
                if (!owner) cf_die(at, "V: unknown field '%.*s' of '%s'", CF_STR_FMT(name.text), record->name);
            }
        } else {
            if (position == record->field_count) cf_die(at, "V: too many fields in '%s' literal", record->name);
            index = (int)position++;
            field = record->fields[index];
        }
        if (embedded) record_literal_field(record, initialized, &field, at);
        else mark_field_initialized(record, initialized + (size_t)index, at);
        if (named) check_field_access(p, owner, &field, at);
        VValue initial = typed_expression(p, 1, field.type);
        initial = clone_bound_slice(p, initial, field.mutable);
        bool convert = owner->module == V_C_NAMESPACE && c_integer_conversion(field.type, initial.type);
        initial = coerce(p, field.type, initial, at, convert);
        if (field.sized_string) initial.string_size = collection_length(p, initial, at).wire + 1;
        store_field(p, value, &field, initial);
        if (end == ')' && kind(p) == ',') {
            VLexer next = p->lex;
            v_advance(&next);
            if (next.token.kind != ')') {
                if (!word_token(next.token)) break;
                v_advance(&next);
                if (next.token.kind != ':') break;
            }
        }
        if (!take(p, ',') && kind(p) != end && (!named || line(p) == at))
            cf_die(line(p), "V: expected ',' or '%c' after field value", end);
        if (record->is_union && kind(p) != end)
            cf_die(line(p), "V: a union literal can initialize only one field");
    }
    if (end == '}') expect(p, '}', "'}' after struct fields");
    if (position && position != record->field_count)
        cf_die(line(p), "V: positional '%s' literal requires all fields", record->name);
    if (source.type) {
        /* Cross-type spreads match by name. Explicit fields win and
         * missing members still receive the destination defaults. */
        const VRecord *from = record_of(source.type);
        for (uint32_t i = 0; i < record->field_count; i++) {
            const VField *dst = &record->fields[i];
            int index = field_index(from, dst->name);
            if (index < 0) continue;
            if (embedded) {
                bool written = false;
                for (size_t j = initialized; j < literal_fields.count; j++) {
                    uint32_t offset = literal_fields.data[j].offset;
                    if (offset >= dst->offset && offset - dst->offset < literal_field_size(dst)) written = true;
                }
                if (written) continue;
                record_literal_field(record, initialized, dst, opening_line);
            } else {
                if (initialized_fields.data[initialized + i]) continue;
                mark_field_initialized(record, initialized + i, opening_line);
            }
            const VField *src = &from->fields[index];
            check_field_access(p, from, src, opening_line);
            check_field_access(p, record, dst, opening_line);
            if (underlying(src->type) != underlying(dst->type))
                cf_die(opening_line, "V: expected %s, got %s: incompatible field '%.*s'",
                       record->name, from->name, CF_STR_FMT(dst->name));
            VValue item = load_field(p, source, src);
            store_field(p, value, dst, coerce(p, dst->type, item, opening_line, false));
        }
    }
    if ((!spread || source.type) && !record->is_union) {
        if (embedded) complete_record_literal(p, record, value, initialized, 0, !record->generic, opening_line);
        else {
            check_literal_fields(p, record, initialized, opening_line);
            initialize_fields(p, record, value, initialized);
        }
    }
    if (embedded) literal_fields.count = initialized;
    else initialized_fields.count = initialized;
    return value;
}

static VRecord *accessible_record(VParser *p, uint16_t module, VToken name) {
    VRecord *record = find_record(module, name.text);
    if (record && !record->public && module != current_module(p))
        cf_die(name.line, "V: struct '%s' is private", record->name);
    return record;
}

static VRecord *register_vlib_record(VParser *p, VToken name);

static VRecord *local_record(const VParser *p, CfStr name) {
    for (VType type = p->local_record; type; type = record_of(type)->previous_local) {
        VRecord *record = record_of(type);
        if (cf_str_eq(cf_str_cstr(record->name), name)) return record;
    }
    return NULL;
}

static VRecord *unqualified_record(VParser *p, VToken name) {
    VRecord *record = local_record(p, name.text);
    if (!record) record = find_record(current_module(p), name.text);
    if (record) return record;
    int module = v_find_import(&p->program->files[p->file], name.text, true);
    if (module >= 0) return accessible_record(p, (uint16_t)module, name);
    if (cf_str_eq(name.text, CF_STR_LIT("Error"))) return record_of(VT_RECORD_BASE);
    record = accessible_record(p, V_BUILTIN_NAMESPACE, name);
    if (!record && name.text.len && isupper((unsigned char)name.text.ptr[0]))
        record = register_vlib_record(p, name);
    return record;
}

static int unqualified_generic_record(VParser *p, CfStr name) {
    int id = find_generic_record(current_module(p), name);
    if (id >= 0) return id;
    int module = v_find_import(&p->program->files[p->file], name, true);
    return module >= 0 ? find_generic_record((uint16_t)module, name) : -1;
}

static void parse_type_arguments(VParser *p, VTypeBindings *bindings, uint8_t first) {
    enter(p);
    expect(p, '[', "'[' before generic type arguments");
    for (uint8_t i = first; i < bindings->params.count; i++) {
        if (i != first) expect(p, ',', "',' between generic type arguments");
        bindings->types[i] = parse_type(p);
    }
    take(p, ',');
    expect(p, ']', "']' after generic type arguments");
    p->depth--;
}

static bool type_application_followed_by(VLexer lex, int suffix) {
    if (lex.token.kind != '[') return false;
    unsigned depth = 1;
    v_advance(&lex);
    while (depth) {
        if (!lex.token.kind) return false;
        if (lex.token.kind == '[') depth++;
        if (lex.token.kind == ']') depth--;
        v_advance(&lex);
    }
    return lex.token.kind == suffix;
}


static bool comptime_implements(VParser *p, VType type, VType interface);

static bool satisfies_type_constraint(VParser *p, VType constraint, VType actual, bool *visited) {
    if (interface_type(constraint)) {
        layout_record(p, record_of(constraint));
        return comptime_implements(p, actual, constraint);
    }
    if (!sum_type(constraint)) return constraint == actual;
    VRecord *sum = record_of(constraint);
    size_t index = sum->type - VT_RECORD_BASE;
    if (visited[index]) return false;
    visited[index] = true;
    layout_record(p, sum);
    for (uint32_t i = 0; i < sum->field_count; i++)
        if (satisfies_type_constraint(p, sum->fields[i].type, actual, visited)) return true;
    return false;
}

static void check_type_constraints(VParser *p, const VTypeBindings *bindings, uint16_t file,
                                   uint16_t binding_id, int at) {
    VLexer after = p->lex;
    uint16_t caller_file = p->file, caller_bindings = p->bindings;
    const char *path = g_cf.diagnostic_file;
    for (uint8_t i = 0; i < bindings->params.count; i++) {
        VLexer constraint_source = bindings->params.constraints[i];
        if (!constraint_source.token.kind) continue;
        p->file = file;
        p->bindings = binding_id;
        p->lex = constraint_source;
        g_cf.diagnostic_file = p->program->files[file].path;
        enter(p);
        VType constraint = parse_type(p);
        p->depth--;
        g_cf.diagnostic_file = path;
        VType actual = bindings->types[i];
        bool visited[V_MAX_RECORDS] = {0};
        if (!satisfies_type_constraint(p, constraint, actual, visited))
            cf_die(at, "V: type '%s' does not satisfy constraint '%s' for '%.*s'",
                   type_name(actual), type_name(constraint), CF_STR_FMT(bindings->params.names[i]));
    }
    p->lex = after;
    p->file = caller_file;
    p->bindings = caller_bindings;
}

static VNamedType *allocate_named_type(int at) {
    if (named_types.count >= VT_CHANNEL_BASE - VT_ALIAS_BASE) cf_die(at, "V: type limit exceeded");
    VNamedType *data = V_RESERVE(named_types, named_types.count + 1, at, "V: cannot allocate named types");
    return &data[named_types.count++];
}

static void specialized_name(char *dest, CfStr name, const VTypeBindings *bindings, int at) {
    cf_str_terminate(dest, name);
    size_t length = name.len;
    for (uint8_t i = 0; i < bindings->params.count; i++) {
        int n = snprintf(dest + length, CF_IDENT_SIZE - length, "%c%s", i ? ',' : '[', type_name(bindings->types[i]));
        if (n < 0 || (size_t)n >= CF_IDENT_SIZE - length - 1) cf_die(at, "V: generic type name is too long");
        length += (size_t)n;
    }
    memcpy(dest + length, "]", 2);
}

static bool infer_literal_bindings(VParser *p, const VGenericRecord *generic, VTypeBindings *bindings, VLexer *argument);

static VType instantiate_type(VParser *p, int id, VToken name, bool layout, VTypeBindings bindings) {
    const VGenericRecord *generic = &generic_records.data[id];
    if (!generic->public && generic->module != current_module(p))
        cf_die(name.line, "V: type '%.*s' is private", CF_STR_FMT(name.text));
    size_t count = generic->is_alias ? named_types.count : record_count;
    for (size_t i = 0; i < count; i++) {
        VType type = (VType)((generic->is_alias ? VT_ALIAS_BASE : VT_RECORD_BASE) + i);
        uint16_t saved;
        if (generic->is_alias) {
            if (alias_of(type)->generic != id + 1) continue;
            saved = alias_of(type)->bindings;
        } else {
            if (record_of(type)->generic != id + 1) continue;
            saved = record_of(type)->bindings;
        }
        if (memcmp(type_bindings.data[saved - 1].types, bindings.types,
                   bindings.params.count * sizeof(*bindings.types))) continue;
        if (generic->is_alias) resolve_alias_type(p, type);
        else if (layout) layout_record(p, record_of(type));
        return type;
    }
    uint16_t binding_id = save_type_bindings(&bindings, name.line);
    check_type_constraints(p, &bindings, generic->file, binding_id, name.line);
    if (generic->is_alias) {
        VType type = (VType)(VT_ALIAS_BASE + named_types.count);
        VNamedType *alias = allocate_named_type(name.line);
        *alias = (VNamedType){.module = generic->module, .file = generic->file, .public = generic->public,
                              .generic = (uint16_t)(id + 1), .bindings = binding_id, .target = generic->body};
        specialized_name(alias->name, generic->name, &bindings, name.line);
        resolve_alias_type(p, type);
        return type;
    }
    VRecord *record = add_record(name.line);
    *record = (VRecord){.type = record->type, .module = generic->module, .file = generic->file,
                        .public = generic->public, .params = generic->params, .noinit = generic->noinit,
                        .attributes = generic->attributes, .heap = generic->heap, .is_sum = generic->is_sum, .is_interface = generic->is_interface,
                        .pack = generic->pack,
                        .alignment = generic->alignment, .body = generic->body, .generic = (uint16_t)(id + 1),
                        .bindings = binding_id};
    specialized_name(record->name, generic->name, &bindings, name.line);
    if (layout) layout_record(p, record);
    return record->type;
}

static VType specialize_type(VParser *p, int id, VToken name, bool layout) {
    const VGenericRecord *generic = &generic_records.data[id];
    VTypeBindings bindings = {.params = generic->type_params};
    if (kind(p) == '[') {
        parse_type_arguments(p, &bindings, 0);
    } else if (kind(p) != '{' || !infer_literal_bindings(p, generic, &bindings, NULL)) {
        cf_die(name.line, "V: generic type '%.*s' requires type arguments", CF_STR_FMT(name.text));
    }
    return instantiate_type(p, id, name, layout, bindings);
}

static VType accessible_alias(VParser *p, uint16_t module, VToken name) {
    VType type = find_alias(module, name.text);
    if (type && module != current_module(p) && !alias_of(type)->public)
        cf_die(name.line, "V: type '%.*s' is private", CF_STR_FMT(name.text));
    if (type) resolve_alias_type(p, type);
    return type;
}

static VType register_vlib_enum(VParser *p, VToken name);

static VType unqualified_alias(VParser *p, VToken name) {
    VType type = accessible_alias(p, current_module(p), name);
    if (type) return type;
    int module = v_find_import(&p->program->files[p->file], name.text, true);
    if (module >= 0) type = accessible_alias(p, (uint16_t)module, name);
    if (!type) type = accessible_alias(p, V_BUILTIN_NAMESPACE, name);
    if (!type && ((p->load_builtin_declarations && !p->declaring_records) || current_module(p) == V_BUILTIN_NAMESPACE) &&
        name.text.len && isupper((unsigned char)name.text.ptr[0]))
        type = register_vlib_enum(p, name);
    return type;
}

static bool declared_type(uint16_t module, CfStr name) {
    return find_alias(module, name) || find_record(module, name) || find_generic_record(module, name) >= 0;
}

static int type_member_module(const VParser *p, CfStr name) {
    uint16_t module = current_module(p);
    if (declared_type(module, name)) return module;
    int imported = v_find_import(&p->program->files[p->file], name, true);
    if (imported >= 0 && declared_type((uint16_t)imported, name)) return imported;
    if (cf_str_eq(name, CF_STR_LIT("string"))) return V_BUILTIN_NAMESPACE;
    return find_alias(V_BUILTIN_NAMESPACE, name) ? V_BUILTIN_NAMESPACE : -1;
}

static VType named_type(VParser *p, uint16_t module, VToken name) {
    bool local = module == current_module(p);
    VType bound = local ? bound_type(p, name.text) : VT_VOID;
    if (bound) return bound;
    VType alias = local ? unqualified_alias(p, name) : accessible_alias(p, module, name);
    if (alias) return alias;
    VRecord *record = local ? unqualified_record(p, name) : accessible_record(p, module, name);
    return record ? record_tag(record) : VT_VOID;
}

static VType c_alias_type(VParser *p, VToken name) {
    VType alias = find_alias(V_C_NAMESPACE, name.text);
    if (alias) {
        resolve_alias_type(p, alias);
        return underlying(alias);
    }
    if (g_cf.target_os == CF_OS_DARWIN) {
        /* Mach port handles are unsigned scalar names, even when vlib
         * declares the C typedefs as empty structs. */
        if (cf_str_eq(name.text, CF_STR_LIT("host_t")) || cf_str_eq(name.text, CF_STR_LIT("task_t")) ||
            cf_str_eq(name.text, CF_STR_LIT("mach_port_t"))) return VT_U32;
        if (cf_str_eq(name.text, CF_STR_LIT("vm_size_t"))) return VT_USIZE;
    }
    return cf_str_eq(name.text, CF_STR_LIT("ptrdiff_t")) ? VT_I64 : VT_VOID;
}

static VType host_c_record_type(VToken name) {
    if (g_cf.target_arch != HOST_ARCH || strcmp(v_target_platform(), v_host_platform())) return VT_VOID;
#define V_C_FIELD_NAMED(label, tag, member, v_type) { .name = CF_STR_INIT(label), .offset = offsetof(struct tag, member), \
                                                     .type = v_type, .packed_int = (v_type) == VT_INT, .public = true, .mutable = true }
#define V_C_FIELD(tag, member, v_type) V_C_FIELD_NAMED(#member, tag, member, v_type)
#define V_C_INT_FIELD(tag, member) V_C_FIELD_NAMED(#member, tag, member, _Generic(((struct tag *)0)->member, \
    signed char: VT_I8, unsigned char: VT_BYTE, short: VT_I16, unsigned short: VT_U16, \
    int: VT_INT, unsigned int: VT_U32, long: sizeof(long) == 8 ? VT_I64 : VT_INT, \
    unsigned long: sizeof(unsigned long) == 8 ? VT_USIZE : VT_U32, \
    long long: VT_I64, unsigned long long: VT_USIZE))
    static const VField pollfd[] = {
        V_C_FIELD(pollfd, fd, VT_INT), V_C_FIELD(pollfd, events, VT_I16), V_C_FIELD(pollfd, revents, VT_I16),
    };
    static const VField timespec[] = {
        V_C_FIELD(timespec, tv_sec, VT_I64), V_C_FIELD(timespec, tv_nsec, VT_I64),
    };
    static const VField timeval[] = {
        V_C_INT_FIELD(timeval, tv_sec), V_C_INT_FIELD(timeval, tv_usec),
    };
    static const VField tm[] = {
        V_C_FIELD(tm, tm_sec, VT_INT), V_C_FIELD(tm, tm_min, VT_INT), V_C_FIELD(tm, tm_hour, VT_INT),
        V_C_FIELD(tm, tm_mday, VT_INT), V_C_FIELD(tm, tm_mon, VT_INT), V_C_FIELD(tm, tm_year, VT_INT),
        V_C_FIELD(tm, tm_wday, VT_INT), V_C_FIELD(tm, tm_yday, VT_INT), V_C_FIELD(tm, tm_isdst, VT_INT),
#if defined(__APPLE__) || defined(__linux__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
        V_C_FIELD(tm, tm_gmtoff, VT_I64), V_C_FIELD(tm, tm_zone, VT_C_STRING),
#endif
    };
    static const VField winsize[] = {
        V_C_FIELD(winsize, ws_row, VT_U16), V_C_FIELD(winsize, ws_col, VT_U16),
        V_C_FIELD(winsize, ws_xpixel, VT_U16), V_C_FIELD(winsize, ws_ypixel, VT_U16),
    };
#if defined(__APPLE__) || defined(__GLIBC__)
    static const VField termios[] = {
        V_C_INT_FIELD(termios, c_iflag), V_C_INT_FIELD(termios, c_oflag),
        V_C_INT_FIELD(termios, c_cflag), V_C_INT_FIELD(termios, c_lflag),
#if defined(__linux__)
        V_C_INT_FIELD(termios, c_line),
#endif
        V_C_INT_FIELD(termios, c_ispeed), V_C_INT_FIELD(termios, c_ospeed),
    };
#endif
    static const VField stat[] = {
        V_C_INT_FIELD(stat, st_dev), V_C_INT_FIELD(stat, st_ino), V_C_INT_FIELD(stat, st_mode),
        V_C_INT_FIELD(stat, st_nlink), V_C_INT_FIELD(stat, st_uid), V_C_INT_FIELD(stat, st_gid),
        V_C_INT_FIELD(stat, st_rdev), V_C_INT_FIELD(stat, st_size), V_C_INT_FIELD(stat, st_blksize),
        V_C_INT_FIELD(stat, st_blocks), V_C_INT_FIELD(stat, st_atime), V_C_INT_FIELD(stat, st_mtime),
        V_C_INT_FIELD(stat, st_ctime),
#ifdef __APPLE__
        V_C_INT_FIELD(stat, st_flags), V_C_INT_FIELD(stat, st_gen),
#endif
    };
    static const VField dirent[] = { V_C_INT_FIELD(dirent, d_ino) };
#ifdef __APPLE__
    static const VField mach_timebase_info[] = {
        V_C_FIELD(mach_timebase_info, numer, VT_U32), V_C_FIELD(mach_timebase_info, denom, VT_U32),
    };
#endif
#undef V_C_INT_FIELD
#undef V_C_FIELD
#undef V_C_FIELD_NAMED
#define V_C_LAYOUT(type) {CF_STR_INIT(#type), sizeof(type), _Alignof(type), NULL, 0}
#define V_C_RECORD(name, type, fields) {CF_STR_INIT(#name), sizeof(type), _Alignof(type), fields, \
                                        sizeof(fields) / sizeof(*fields)}
#define V_C_STRUCT(tag) V_C_RECORD(tag, struct tag, tag)
    static const struct {
        CfStr name;
        uint32_t size, alignment;
        const VField *fields;
        size_t field_count;
    } layouts[] = {
        V_C_STRUCT(pollfd), V_C_STRUCT(timespec), V_C_STRUCT(timeval), V_C_STRUCT(tm), V_C_STRUCT(winsize),
        V_C_STRUCT(stat), V_C_STRUCT(dirent),
#if defined(__APPLE__) || defined(__GLIBC__)
        V_C_STRUCT(termios),
#endif
        V_C_LAYOUT(pthread_mutex_t), V_C_LAYOUT(pthread_mutexattr_t),
        V_C_LAYOUT(pthread_cond_t), V_C_LAYOUT(pthread_condattr_t),
        V_C_LAYOUT(pthread_rwlock_t), V_C_LAYOUT(pthread_rwlockattr_t),
        V_C_LAYOUT(pthread_attr_t), V_C_LAYOUT(sem_t), V_C_LAYOUT(atomic_uintptr_t),
#ifdef __APPLE__
        V_C_RECORD(mach_timebase_info_data_t, mach_timebase_info_data_t, mach_timebase_info),
#endif
    };
#undef V_C_STRUCT
#undef V_C_RECORD
#undef V_C_LAYOUT
    for (size_t i = 0; i < sizeof(layouts) / sizeof(*layouts); i++) {
        if (!cf_str_eq(name.text, layouts[i].name)) continue;
        for (VType type = VT_RECORD_BASE; type < VT_RECORD_BASE + record_count; type++) {
            const VRecord *record = record_of(type);
            if (record->module == V_C_NAMESPACE && cf_str_eq(name.text, cf_str_cstr(record->name + 2))) return type;
        }
        VRecord *record = add_record(name.line);
        *record = (VRecord){.type = record->type, .module = V_C_NAMESPACE, .size = layouts[i].size,
                            .alignment = layouts[i].alignment, .public = true, .laid_out = true,
                            .opaque_c = !layouts[i].field_count};
        snprintf(record->name, sizeof(record->name), "C.%.*s", CF_STR_FMT(name.text));
        for (size_t j = 0; j < layouts[i].field_count; j++) add_field(record, layouts[i].fields[j], name.line);
        if (layouts[i].fields == dirent) {
            VType bytes = array_tag(VT_BYTE, sizeof(((struct dirent *)0)->d_name), name.line);
            add_field(record, (VField){.name = CF_STR_INIT("d_name"), .offset = offsetof(struct dirent, d_name),
                                       .type = bytes, .public = true, .mutable = true, .inline_array = true}, name.line);
        }
#if defined(__APPLE__) || defined(__GLIBC__)
        if (layouts[i].fields == termios) {
            VType controls = array_tag(VT_BYTE, sizeof(((struct termios *)0)->c_cc), name.line);
            add_field(record, (VField){.name = CF_STR_INIT("c_cc"), .offset = offsetof(struct termios, c_cc),
                                       .type = controls, .public = true, .mutable = true, .inline_array = true}, name.line);
        }
#endif
        return record->type;
    }
    return VT_VOID;
}

static bool c_symbol(CfStr name);

static CfStr c_field_name(CfStr name) {
    return name.len && name.ptr[0] == '@' ? cf_str(name.ptr + 1, name.len - 1) : name;
}

static VType declared_c_record_type(VParser *p, VToken name) {
    VType known = host_c_record_type(name);
    if (known) return known;
    if (g_cf.target_arch != HOST_ARCH || strcmp(v_target_platform(), v_host_platform())) return VT_VOID;
    size_t index = c_records.count;
    uint16_t module = current_module(p);
    for (size_t i = 0; i < c_records.count; i++) {
        const VCRecordDeclaration *candidate = &c_records.data[i];
        if (!cf_str_eq(name.text, candidate->name)) continue;
        if (p->program->files[candidate->file].module == module) {
            index = i;
            break;
        }
        if (index == c_records.count) index = i;
    }
    if (index == c_records.count) return VT_VOID;
    VCRecordDeclaration declaration = c_records.data[index];
    if (declaration.type) return declaration.type;
    if (declaration.resolving) cf_die(name.line, "V: recursive C record layout");
    c_records.data[index].resolving = true;

    VLexer saved = p->lex;
    uint16_t saved_file = p->file;
    p->file = declaration.file;
    p->lex = declaration.body;
    expect(p, '{', "'{' before C record fields");
    VRecord *record = add_record(name.line);
    record->module = V_C_NAMESPACE;
    record->public = true;
    snprintf(record->name, sizeof(record->name), "C.%.*s", CF_STR_FMT(name.text));
    bool mutable = false;
    while (!take(p, '}')) {
        if (take(p, V_PUB) || kind(p) == V_MUT) {
            mutable = take(p, V_MUT);
            expect(p, ':', "':' before C record fields");
            continue;
        }
        VToken field = field_selector(p, "a C record field", NULL);
        bool volatile_field = cf_str_eq(field.text, CF_STR_LIT("volatile"));
        if (volatile_field) field = field_selector(p, "a C record field", NULL);
        if (!c_symbol(c_field_name(field.text))) cf_die(field.line, "V: invalid C record field name");
        VType type = parse_type(p);
        bool inline_array = array_type(type) && array_of(type).length;
        if (array_type(type) && !inline_array)
            cf_die(field.line, "V: C record array fields need a fixed length");
        add_field(record, (VField){.name = field.text, .type = type, .public = true, .mutable = mutable,
                                   .inline_array = inline_array, .packed_int = type == VT_INT,
                                   .volatile_cell = volatile_field}, field.line);
    }
    p->lex = saved;
    p->file = saved_file;
    uint32_t count = record->field_count;
    VCLayoutField *fields = count ? calloc(count, sizeof(*fields)) : NULL;
    if (count && !fields) cf_die(name.line, "V: cannot collect C record field layouts");
    for (uint32_t i = 0; i < count; i++) {
        const VField *field = &record->fields[i];
        uint32_t size = field->packed_int ? 4 : element_stride(field->type);
        if (field->inline_array) {
            VArrayType array = array_of(field->type);
            uint64_t bytes = (uint64_t)array.length * element_stride(array.element);
            if (bytes > INT32_MAX) cf_die(name.line, "V: C record field is too large");
            size = (uint32_t)bytes;
        }
        fields[i] = (VCLayoutField){.name = c_field_name(field->name), .size = size};
    }
    uint32_t alignment = 1;
    bool probed = false;
    if (!(g_cf.cli_flags & CLI_BARE_METAL)) {
        uint16_t files[V_MAX_FILES];
        size_t file_count = c_header_scope(p->program, p->program->files[declaration.file].module, files);
        probed = v_probe_c_record(files, file_count, name.text, declaration.c_typedef, fields, count,
                                  &record->size, &alignment) &&
                 alignment >= 1 && alignment <= 16 && (alignment & (alignment - 1)) == 0;
    }
    if (probed) {
        for (uint32_t i = 0; i < count; i++) record->fields[i].offset = fields[i].offset;
    } else {
        /* No usable host layout: bare-metal output or a probe that fails
         * against freestanding headers (e.g. Vinix's pthread.h). Lay the
         * record out locally from its V-side field declarations with
         * natural alignment, as native V does, instead of dying. */
        uint64_t offset = 0;
        alignment = 1;
        for (uint32_t i = 0; i < count; i++) {
            const VField *field = &record->fields[i];
            uint32_t falign = field->packed_int ? 4 :
                              field->inline_array ? storage_alignment(array_of(field->type).element) :
                                                    storage_alignment(field->type);
            if (!falign) falign = 1;
            if (falign > alignment) alignment = falign;
            offset = (offset + falign - 1) & ~(uint64_t)(falign - 1);
            if (offset + fields[i].size > INT32_MAX)
                cf_die(name.line, "V: C record '%s' layout is too large", record->name);
            record->fields[i].offset = (uint32_t)offset;
            offset += fields[i].size;
        }
        record->size = count ? (uint32_t)align_size((uint32_t)offset, alignment) : 0;
    }
    free(fields);
    record->alignment = alignment;
    record->opaque_c = !count;
    record->laid_out = true;
    c_records.data[index].type = record->type;
    c_records.data[index].resolving = false;
    return record->type;
}

static VType accessible_pointer_target(VParser *p, VType type, int at) {
    VType target = single_pointer_target(type);
    if (target || !pointer_type(type)) return target;
    const VPointerType *pointer = &pointer_types.data[underlying(type) - VT_POINTER_BASE];
    if (pointer->depth != 1 || strncmp(pointer->name, "&C.", 3)) return VT_VOID;
    VToken name = {cf_str_cstr(pointer->name + 3), V_NAME, at};
    target = declared_c_record_type(p, name);
    return target && !record_of(target)->opaque_c ? target : VT_VOID;
}

static VValue bool_string(VParser *p, VValue value) {
    VValue yes = string_constant(p, "true"), no = string_constant(p, "false");
    return (VValue){.type = VT_STRING, .wire = emit(p, OP_MUX, FLAG_PURE, 0,
                                                  yes.wire, no.wire, value.wire, 0)};
}

static VValue error_string(VParser *p, VValue error, int at);
static VValue interpolated_value(VParser *p, VValue value, int at);
static VValue display_rune(VParser *p, VValue value);
static bool displayable_aggregate(VType type);

static VValue display_expression(VParser *p) {
    unsigned previous = p->display_depth;
    p->display_depth = p->depth + 1;
    VValue value = expression(p, 1);
    p->display_depth = previous;
    return value;
}

static VValue print_value(VParser *p, VValue value, bool newline) {
    if (c_pointer(value.type) || channel_type(value.type) || int128_type(value.type) || displayable_aggregate(value.type) ||
        floating(value.type) || enum_type(value.type) || callback_type(value.type))
        value = interpolated_value(p, value, line(p));
    value.type = underlying(value.type);
    if (value.type == VT_ERROR) value = error_string(p, value, line(p));
    if (value.type == VT_RUNE) value = display_rune(p, value);
    if (narrow_integer(value.type)) value.type = VT_INT;
    if (value.type == VT_INT && cf_target_ilp32()) value.type = VT_I32;
    if (value.type == VT_BOOL) value = bool_string(p, value);
    if (value.type == VT_STRING && newline) {
        native_call(p, "puts", VT_INT, &value, 1, 1);
    } else {
        const char *format;
        switch (value.type) {
        case VT_STRING: format = "%s"; break;
        case VT_U32: format = newline ? "%u\n" : "%u"; break;
        case VT_I32: format = newline ? "%d\n" : "%d"; break;
        case VT_INT: case VT_I64: format = newline ? "%" PRId64 "\n" : "%" PRId64; break;
        case VT_USIZE: format = newline ? "%" PRIu64 "\n" : "%" PRIu64; break;
        default: cf_die(line(p), "V: print expects a string, integer, or bool");
        }
        VValue args[] = {string_constant(p, format), value};
        native_call(p, "printf", VT_INT, args, 2, 1);
    }
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static VValue math_call(VParser *p, VToken name) {
    bool min = cf_str_eq(name.text, CF_STR_LIT("min"));
    bool max = cf_str_eq(name.text, CF_STR_LIT("max"));
    bool abs = cf_str_eq(name.text, CF_STR_LIT("abs"));
    bool sqrtf = cf_str_eq(name.text, CF_STR_LIT("sqrtf"));
    bool sqrt = cf_str_eq(name.text, CF_STR_LIT("sqrt"));
    bool finite = cf_str_eq(name.text, CF_STR_LIT("is_finite"));
    if (!min && !max && !abs && !sqrtf && !sqrt && !finite)
        cf_die(name.line, "V: unsupported math function '%.*s'", CF_STR_FMT(name.text));
    VValue a = expression(p, 1), b = {0};
    if (min || max) {
        expect(p, ',', "',' between math arguments");
        b = coerce(p, a.type, expression(p, 1), name.line, false);
    }
    expect(p, ')', "')' after math arguments");
    if (sqrtf || sqrt || finite) a = coerce(p, sqrtf ? VT_F32 : VT_F64, a, name.line, false);
    if (sqrtf || sqrt) return float_op(p, OP_FSQRT, a, WIRE_NONE);
    if (finite) return compare(p, CC_LT, float_op(p, OP_FABS, a, WIRE_NONE), float_constant(p, a.type, INFINITY));
    if (!floating(a.type)) require_type(name.line, VT_INT, a);
    if (abs) {
        if (floating(a.type)) return float_op(p, OP_FABS, a, WIRE_NONE);
        a.wire = op(p, OP_ABS, a.wire, WIRE_NONE);
        return normalize_register(p, a);
    }
    VValue choose_a = compare(p, min ? CC_LT : CC_GT, a, b);
    if (floating(a.type)) {
        /* Preserve the NaN operand. When both operands are ordered and equal,
         * the reference function returns its second argument. */
        VValue a_nan = compare(p, CC_NE, a, a), b_nan = compare(p, CC_NE, b, b);
        uint16_t ordered_b = op(p, OP_LNOT, b_nan.wire, WIRE_NONE);
        choose_a.wire = op(p, OP_OR, a_nan.wire, op(p, OP_AND, ordered_b, choose_a.wire));
    }
    return (VValue){.type = a.type, .wire = emit(p, OP_MUX, FLAG_PURE | flags(a.type), 0,
                                                a.wire, b.wire, choose_a.wire, 0)};
}

/* Private V calls pass record arguments by address. The callee copies each
 * argument into its own frame and returns records to caller-owned storage. */
static VValue invoke_with_context(VParser *p, uint8_t op_code, int target, VType type,
                                  const VValue *args, uint8_t count, VValue context) {
    bool indirect = indirect_result(type), owns = owns_array_result(type);
    if (!indirect && !owns && !context.type) return call(p, op_code, target, type, args, count, count);
    uint8_t abi_count = native_parameter_count(type, count, line(p));
    VValue abi_args[MAX_CALL_ARGS], result = {0};
    if (indirect) {
        result = result_type(type) ? new_result(p, type) : new_record(p, type);
        abi_args[0] = result;
    }
    if (count) memcpy(abi_args + indirect, args, count * sizeof(*args));
    if (owns) {
        abi_args[abi_count - 1] = p->array_scope;
        p->array_scope_used = true;
    }
    if (context.type) {
        if (abi_count == MAX_CALL_ARGS) cf_die(line(p), "V: too many closure parameters");
        abi_args[abi_count++] = context;
    }
    VValue returned = call(p, op_code, target, indirect ? VT_VOID : type, abi_args, abi_count, abi_count);
    VValue value = indirect ? result : returned;
    value.writable = array_type(type) || map_type(type);
    return value;
}

static VValue invoke(VParser *p, uint8_t op_code, int target, VType type, const VValue *args, uint8_t count) {
    return invoke_with_context(p, op_code, target, type, args, count, (VValue){0});
}

static bool capture_comptime_binding(VParser *p, VToken name, bool mutable, const VComptimeField **captures);
#include "closure_lowering.inc"
#include "error_lowering.inc"

static void v_warning(const VParser *p, int at, const char *format, ...) {
    const char *mode = cf_safe_getenv("CF_V_WARNINGS");
    if (mode && !strcmp(mode, "off")) return;
    va_list args;
    va_start(args, format);
    if (mode && !strcmp(mode, "error")) {
        char message[1024];
        vsnprintf(message, sizeof(message), format, args);
        va_end(args);
        cf_die(at, "V: %s", message);
    }
    const char *path = p->program->files[p->file].path;
    if (path) fprintf(stderr, "cfabric: %s:%d: warning: V: ", path, at);
    else fprintf(stderr, "cfabric: line %d: warning: V: ", at);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
}

static void report_deprecation(VParser *p, const VFunction *function, int at) {
    const VDeprecation *deprecated = &function->deprecated;
    if (!deprecated->present) return;
    if (deprecated->deadline.len) {
        time_t now = time(NULL);
        struct tm date;
        char today[11];
        if (gmtime_r(&now, &date) && strftime(today, sizeof(today), "%Y-%m-%d", &date) &&
            memcmp(today, deprecated->deadline.ptr, 10) >= 0)
            cf_die(at, "V: function '%.*s' has been deprecated since %.*s", CF_STR_FMT(function->name),
                   CF_STR_FMT(deprecated->deadline));
    }
    if (deprecated->message.len)
        v_warning(p, at, "function '%.*s' is deprecated, %.*s", CF_STR_FMT(function->name),
                  CF_STR_FMT(deprecated->message));
    else v_warning(p, at, "function '%.*s' is deprecated", CF_STR_FMT(function->name));
}

static VValue terminating_call(VParser *p, VValue value) {
    emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    value.terminates = true;
    return value;
}

/* Direct calls can pass explicit byte lengths for immutable strings. */
static bool sized_parameter(const VFunction *function, uint8_t i) {
    return underlying(function->params[i]) == VT_STRING && !parameter_bit(function->mutable_params, i);
}

/* Ordinary functions start with the callback ABI and may need a sized
 * entry point. Builtin string methods start sized and need the reverse
 * when referenced as unbound functions (for example string.trim_space). */
static int string_abi_variant(int id, unsigned extra, int at) {
    VFunction *function = &functions[id];
    if (function->string_abi_variant) return function->string_abi_variant;
    if (g_cf.core_count == MAX_CORES) cf_die(at, "V: too many functions for sized string parameters");
    const IPCore *source = &g_cf.cores[id];
    uint16_t variant = (uint16_t)g_cf.core_count++;
    function->string_abi_variant = variant;
    functions[variant] = *function;
    functions[variant].sized_params = extra != 0;
    if (!extra) functions[variant].receiver = VT_VOID;
    IPCore *core = &g_cf.cores[variant];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), ".Lcf_v_sized_%u", id);
    core->is_static = true;
    core->ret_type = source->ret_type;
    core->num_params = native_parameter_count(function->result, function->param_count + extra, at);
    core->param_offset = cf_reserve_param_types(core->num_params);
    core->body_param_offset = source->body_param_offset;
    unsigned n = function->param_count + indirect_result(function->result);
    CType *dst = g_cf.param_types + core->param_offset;
    memcpy(dst, g_cf.param_types + source->param_offset, n * sizeof(*dst));
    for (unsigned i = 0; i < extra; i++) dst[n++] = abi_type(VT_INT);
    if (extra && underlying(function->result) == VT_STRING) dst[n - 1] = abi_type(VT_POINTER);
    if (n < core->num_params) dst[n] = abi_type(VT_POINTER);
    return variant;
}

static VValue invoke_function(VParser *p, int id, const VValue *args, int at) {
    const VFunction *function = &functions[id];
    report_deprecation(p, function, at);
    if (function->unsafe_call && !p->unsafe) {
        v_warning(p, at, "call to '%.*s' requires an unsafe block", CF_STR_FMT(function->name));
    }
    uint8_t count = function->param_count;
    VValue string_args[MAX_CALL_ARGS], size_out = {0};
    if (vlib_string_receiver(function->receiver, p->program->files[function->file].module)) {
        memcpy(string_args, args, count * sizeof(*args));
        VValue length = collection_length(p, args[0], at);
        string_args[count++] = length;
        if (function->param_count == 2 && function->params[1] == VT_INT &&
            cf_str_eq(function->name, CF_STR_LIT("repeat"))) {
            VValue copies = {.type = VT_I64, .wire = args[1].wire};
            length.type = VT_I64;
            VValue bytes = int_op(p, OP_MUL, length, copies);
            guard_or_panic(p, compare(p, CC_LT, bytes, constant(p, VT_I64, INT32_MAX)).wire,
                           "V string is too long");
        }
        if (underlying(function->result) == VT_STRING) {
            size_out = stack_value(p, VT_POINTER, reserve_stack(p, 4, 4));
            string_args[count++] = size_out;
        }
        args = string_args;
    } else {
        unsigned extra = 0;
        bool sized = false;
        for (uint8_t i = 0; i < count; i++) {
            if (!sized_parameter(function, i)) continue;
            extra++;
            sized |= args[i].string_size != 0;
        }
        bool sized_result = underlying(function->result) == VT_STRING;
        extra += sized_result;
        if ((sized || sized_result) && !function->capture_count && g_cf.cores[id].num_params + extra <= MAX_CALL_ARGS) {
            memcpy(string_args, args, count * sizeof(*args));
            for (uint8_t i = 0; i < function->param_count; i++) {
                if (!sized_parameter(function, i)) continue;
                string_args[count++] = args[i].string_size
                    ? (VValue){.type = VT_INT, .wire = args[i].string_size - 1} : constant(p, VT_INT, -1);
            }
            if (sized_result) {
                size_out = stack_value(p, VT_POINTER, reserve_stack(p, 4, 4));
                string_args[count++] = size_out;
            }
            args = string_args;
            id = string_abi_variant(id, extra, at);
        }
    }
    VValue value = invoke(p, OP_CORE_CALL, id, function->result, args, count);
    value.reference_result = record_type(single_pointer_target(value.type));
    if (size_out.type)
        value.string_size = load_field(p, size_out, &(VField){.type = VT_INT, .packed_int = true}).wire + 1;
    return function->noreturn && !function->inactive ? terminating_call(p, value) : value;
}

static int specialize_qualified_function(VParser *p, uint16_t module, VToken name, VType receiver,
                                         CfStr owner, bool explicit_types, VType callback);

static int specialize_function(VParser *p, uint16_t module, VToken name, VType receiver, bool explicit_types) {
    return specialize_qualified_function(p, module, name, receiver, (CfStr){0}, explicit_types, VT_VOID);
}

static int method_module(VType type) {
    if (!alias_type(type) && (array_type(type) || map_type(type))) {
        if (array_type(type)) {
            VArrayType array = array_of(type);
            if (array.length) return -1;
            if (vlib_scalar_receiver(array.element)) return V_BUILTIN_NAMESPACE;
        }
        do {
            if (array_type(type)) type = array_of(type).element;
            else if (map_type(type)) type = array_of(record_of(type)->fields[1].type).element;
            else if (option_type(type)) type = record_of(type)->fields[0].type;
            else break;
            VType target = single_pointer_target(type);
            if (target) type = target;
        } while (!alias_type(type));
    }
    if (alias_type(type)) return alias_of(type)->module;
    return record_type(type) ? record_of(type)->module : -1;
}

static int register_vlib_function(VParser *p, VType receiver, VToken name);

static int find_method(VParser *p, VValue receiver, VToken name, bool required) {
    int module = method_module(receiver.type);
    if (pointer_type(receiver.type) && !single_pointer_target(receiver.type)) module = current_module(p);
    int id = module < 0 ? -1 : find_function(p, (uint16_t)module, name.text, receiver.type);
    if (id < 0 && module >= 0) id = specialize_function(p, (uint16_t)module, name, receiver.type, false);
    if (id < 0 && module == V_BUILTIN_NAMESPACE &&
        (record_type(receiver.type) || (required && array_type(receiver.type))))
        id = register_vlib_function(p, receiver.type, name);
    if (id < 0 && alias_type(receiver.type) &&
        (record_type(receiver.type) || array_type(receiver.type) || alias_of(receiver.type)->enum_base ||
         alias_type(alias_of(receiver.type)->aliased))) {
        receiver.type = alias_of(receiver.type)->aliased;
        return find_method(p, receiver, name, required);
    }
    if (id < 0) {
        if (required) cf_die(name.line, "V: unknown method '%.*s' on '%s'", CF_STR_FMT(name.text),
                             type_name(receiver.type));
        return -1;
    }
    if (module != current_module(p) && !functions[id].public && !generic_member_access(p, receiver.type))
        cf_die(name.line, "V: method '%.*s' is private", CF_STR_FMT(name.text));
    return id;
}

static VType method_receiver_type(VType type) {
    VType target = single_pointer_target(type);
    return record_type(target) ? target : type;
}

static int find_generic_function(uint16_t module, CfStr name, VType receiver, CfStr owner);

static VEmbeddedMethod embedded_method(VParser *p, VType type, VToken name, bool generic) {
    VEmbeddedMethod best = {.function = -1};
    const VRecord *record = record_of(type);
    size_t count = record->is_interface ? record->parents.count : record->field_count;
    for (size_t i = 0; i < count; i++) {
        const VField *field = record->is_interface ? NULL : &record->fields[i];
        if (field && !field->embedded) continue;
        VType parent = field ? field->type : record->parents.data[i];
        int direct = generic ? find_generic_function(method_module(parent), name.text, parent, (CfStr){0})
                             : find_method(p, (VValue){.type = parent}, name, false);
        if (direct < 0 && field && interface_type(parent)) continue;
        VEmbeddedMethod method = direct >= 0 ? (VEmbeddedMethod){.function = direct, .receiver = parent} :
                                embedded_method(p, parent, name, generic);
        if (method.function < 0) continue;
        if (field) method.offset += field->offset;
        method.depth++;
        if (best.function < 0 || method.depth < best.depth) best = method;
        else if (method.depth == best.depth) best.ambiguous = true;
    }
    return best;
}

static VEmbeddedMethod find_embedded_method(VParser *p, VType type, VToken name) {
    return embedded_method(p, type, name, false);
}

static VValue embedded_method_receiver(VParser *p, VValue receiver, VEmbeddedMethod method, int at) {
    /* Embedded interface members are flattened. The parent can have a
     * different order, so rebuild its view from the concrete slots. */
    if (interface_type(receiver.type)) return project_interface(p, method.receiver, receiver, at);
    VField field = {.type = method.receiver, .offset = method.offset, .mutable = true};
    return load_field(p, receiver, &field);
}

static bool arithmetic_method_name(int kind) {
    return kind == '+' || kind == '-' || kind == '*' || kind == '/' || kind == '%';
}

static int find_comparison_method(VParser *p, VValue receiver, VToken operator) {
    receiver.type = method_receiver_type(receiver.type);
    if (!record_type(receiver.type) && !alias_type(receiver.type)) return -1;
    switch (operator.kind) {
    case V_EQ: case V_NE: operator.text = CF_STR_LIT("=="); break;
    case '<': case '>': case V_LE: case V_GE: operator.text = CF_STR_LIT("<"); break;
    default: return -1;
    }
    return find_method(p, receiver, operator, false);
}

static VValue operator_argument(VParser *p, VType type, VValue operand, int at) {
    if (record_type(operand.type) && underlying(single_pointer_target(type)) == underlying(operand.type)) {
        operand.type = type;
        operand.writable = false;
        return operand;
    }
    return coerce(p, type, operand, at, false);
}

static int arithmetic_operator(VParser *p, VType lhs, bool literal, VType rhs, uint8_t operation, int at) {
    VType array = array_pointer_target(lhs);
    VType receiver = array ? array : method_receiver_type(lhs);
    /* A literal can take the right operand's numeric alias. Keep the
     * original operand order when calling the operator method. */
    if (literal && numeric_base(rhs) != rhs) receiver = rhs;
    if (!alias_type(receiver) && !record_type(receiver)) return -1;
    VToken name = {.line = at};
    switch (operation) {
    case OP_ADD: name.text = CF_STR_LIT("+"); break;
    case OP_SUB: name.text = CF_STR_LIT("-"); break;
    case V_OP_POWER: name.text = CF_STR_LIT("**"); break;
    case OP_MUL: name.text = CF_STR_LIT("*"); break;
    case OP_SDIV: name.text = CF_STR_LIT("/"); break;
    case OP_SMOD: name.text = CF_STR_LIT("%"); break;
    default: return -1;
    }
    return find_method(p, (VValue){.type = receiver}, name, record_type(lhs));
}

static VValue arithmetic_method(VParser *p, VValue lhs, VValue rhs, uint8_t operation, int at) {
    int id = arithmetic_operator(p, lhs.type, lhs.numeric_literal, rhs.type, operation, at);
    if (id < 0) return (VValue){0};
    VType array = array_pointer_target(lhs.type);
    if (array) {
        guard_or_panic(p, lhs.wire, "nil array reference");
        lhs.type = array;
    }
    VValue args[] = {
        operator_argument(p, functions[id].params[0], lhs, at),
        operator_argument(p, functions[id].params[1], rhs, at),
    };
    return invoke_function(p, id, args, at);
}

static VValue record_equality(VParser *p, VValue lhs, VValue rhs, int at);

static VValue lower_record_comparison(VParser *p, int id, VToken operator, VValue lhs, VValue rhs) {
    bool reference_equality = (operator.kind == V_EQ || operator.kind == V_NE) &&
        (record_type(single_pointer_target(lhs.type)) || record_type(single_pointer_target(rhs.type)));
    uint32_t done = 0;
    uint16_t result = WIRE_NONE;
    if (reference_equality) {
        done = label(p);
        result = typed_slot(p, VT_BOOL);
        if (pointer_type(lhs.type) && pointer_type(rhs.type)) {
            VValue identical = compare(p, CC_EQ, lhs, rhs);
            write_slot(p, result, identical);
            branch(p, OP_BRNZ, identical.wire, done);
            branch(p, OP_BRZ, lhs.wire, done);
            branch(p, OP_BRZ, rhs.wire, done);
        } else {
            write_slot(p, result, constant(p, VT_BOOL, 0));
            branch(p, OP_BRZ, pointer_type(lhs.type) ? lhs.wire : rhs.wire, done);
        }
    }

    VValue value;
    if (id < 0) {
        /* Read the pointees in place, after the identity and nil checks. */
        lhs.type = method_receiver_type(lhs.type);
        rhs.type = method_receiver_type(rhs.type);
        value = record_equality(p, lhs, rhs, operator.line);
    } else {
        const VFunction *function = &functions[id];
        bool reverse = operator.kind == '>' || operator.kind == V_LE;
        VValue args[] = {
            operator_argument(p, function->params[0], reverse ? rhs : lhs, operator.line),
            operator_argument(p, function->params[1], reverse ? lhs : rhs, operator.line),
        };
        value = invoke_function(p, id, args, operator.line);
    }
    if (reference_equality) {
        write_slot(p, result, value);
        mark(p, done);
        value = read_slot(p, VT_BOOL, result);
    }
    if (operator.kind == V_NE || operator.kind == V_LE || operator.kind == V_GE)
        value.wire = emit(p, OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, value.wire, WIRE_NONE, WIRE_NONE, 0);
    return value;
}

static VRecord *argument_record(VType type) {
    if (option_type(type)) type = record_of(type)->fields[0].type;
    if (pointer_type(type)) type = single_pointer_target(type);
    return record_type(type) ? record_of(type) : NULL;
}

static VValue named_record_argument(VParser *p, VType type, VRecord *record, int at) {
    if (record->noinit && !record->params && record->module != current_module(p))
        cf_die(at, "V: @[noinit] struct '%s' can only be initialized in its own module", record->name);
    VValue value = record_init(p, record, ')', at);
    VType payload = option_type(type) ? record_of(type)->fields[0].type : type;
    if (pointer_type(payload)) {
        value = retain_record_storage(p, value, at);
        value.type = payload;
    }
    return option_type(type) ? pack_option(p, type, value, at) : value;
}

static bool array_reference_argument(VType target, VType source) {
    return target && array_type(source) &&
        (target == source || (!array_of(target).length && array_of(source).length &&
                              array_of(target).element == array_of(source).element));
}

/* V voidptr parameters borrow an address. Values without stable storage
 * need a retained cell, including promoted scalars in a variadic tail. */
static VValue void_pointer_argument(VParser *p, VValue value, bool variadic, int at) {
    if (c_pointer(value.type) || callback_type(value.type) || (!variadic && is_int_zero(value))) return value;
    if (array_type(value.type))
        return (VValue){.type = VT_POINTER, .wire = array_data(p, value)};
    if (record_type(value.type)) {
        if (!value.stable_record && !value.addressable_record)
            value = retain_record_storage(p, value, at);
        return (VValue){.type = VT_POINTER, .wire = value.wire};
    }
    VType base = underlying(value.type);
    if (base == VT_STRING) return allocate_string_reference(p, value, VT_POINTER, at);
    if (!integer_width(base) && !floating(base) && base != VT_BOOL && base != VT_RUNE) return value;
    if (variadic) {
        if (base == VT_F32) value = coerce(p, VT_F64, value, at, true);
        else if (cf_type_size(abi_type(base)) < cf_type_size(abi_type(VT_INT)))
            value.type = VT_INT;
    }
    return scalar_reference_copy(p, value, VT_POINTER, at);
}

static VValue parse_variadic_args(VParser *p, VType type) {
    int at = line(p);
    if (take(p, V_INCLUSIVE)) {
        VValue value = typed_expression(p, 1, type);
        take(p, ',');
        if (kind(p) != ')') cf_die(line(p), "V: a spread must supply all variadic arguments");
        if (underlying(value.type) == type) {
            value.type = type;
            return value;
        }
        return coerce(p, type, value, at, false);
    }
    size_t base = array_items.count;
    VType element = array_of(type).element;
    while (kind(p) != ')') {
        int element_line = line(p);
        if (kind(p) == V_INCLUSIVE) cf_die(element_line, "V: a spread must supply all variadic arguments");
        VRecord *record = argument_record(element);
        VValue item = record && word_token(token(p)) && peek(p) == ':'
            ? named_record_argument(p, element, record, element_line)
            : typed_expression(p, 1, element);
        if (array_items.count == base && kind(p) == ')' && item.type == type && sum_type(element) &&
            sum_variant_index(record_of(element), type, (CfStr){0}) < 0)
            return item;
        if (element == VT_POINTER) item = void_pointer_argument(p, item, true, element_line);
        if (array_reference_argument(array_pointer_target(element), item.type)) {
            item = transfer_array(p, item, application_allocations(p, element_line), V_RECORD_TRANSFER, true);
            item.type = element;
        }
        collect_array_item(p, item, element, element_line);
        if (!take(p, ',') && !p->lex.newline_before) break;
    }
    return finish_array_items(p, type, base);
}

static VValue mutable_argument(VParser *p, VValue value) {
    if (value.borrowed_option && value.option_address) value.wire = value.option_address - 1;
    if (!array_type(value.type)) return value;
    value.snapshot_data = 0;
    if (value.array_binding) value.wire = value.array_binding - 1;
    if (!value.array_slot) return value;
    /* Elements can share a descriptor (notably the empty array). Give the
     * slot a private binding on its first mutation or address-taking. */
    VValue address = {.type = VT_POINTER, .wire = value.array_slot - 1};
    VValue owner = {.type = VT_POINTER, .wire = value.element_owner - 1, .shared_owner = true};
    guard_or_panic(p, owner.wire, "array mutation requires an allocation owner");
    uint32_t ready = label(p);
    branch(p, OP_BRNZ, load_field(p, value, &array_field_owner).wire, ready);
    VField field = {.type = value.type};
    store_field(p, address, &field, new_array_binding(p, value, owner));
    mark(p, ready);
    return load_field(p, address, &field);
}

static VValue mutable_field_address(VParser *p, VType type, int at);

static VValue subscript_expression(VParser *p, int at);
static void check_index_bounds(VParser *p, VValue collection, VValue index, int at);

static VValue mutable_cell_argument(VParser *p, VType type, int at) {
    unsigned groups = 0;
    while (take(p, '(')) groups++;
    VValue address;
    if (take(p, '*')) {
        if (!p->unsafe) {
            int id = kind(p) == V_NAME ? find_local(p, token(p).text) : -1;
            if (id < 0 || !p->locals[id].iteration_ref || !record_type(type) ||
                (peek(p) != ',' && peek(p) != ')'))
                cf_die(at, "V: passing a dereferenced mutable argument requires unsafe");
        }
        address = prefix(p);
        VType actual = single_pointer_target(address.type);
        if (type != actual)
            cf_die(at, "V: expected a mutable %s reference, got %s", type_name(type), type_name(address.type));
        guard_or_panic(p, address.wire, "cannot pass a nil mutable reference");
    } else if (kind(p) == '&' || kind(p) == V_UNSAFE) {
        /* A temporary pointer still needs its own writable slot. Rebinding
         * that slot leaves the caller's object in place. */
        VValue value = typed_expression(p, 1, type);
        value = coerce(p, type, value, at, c_pointer(type) && c_pointer(value.type));
        VValue size = constant(p, VT_USIZE, cf_type_size(abi_type(type)));
        address = allocate_application(p, size, 8, "temporary mutable arguments", at);
        store_field(p, address, &(VField){.type = type}, value);
    } else if (kind(p) == V_NAME && peek(p) == '.') {
        address = mutable_field_address(p, type, at);
    } else if (kind(p) == V_NAME && peek(p) == '[' && c_pointer(type)) {
        VToken name = token(p);
        int id = find_local(p, name.text);
        if (id < 0 || !p->locals[id].mutable || !array_type(p->locals[id].type) ||
            array_of(p->locals[id].type).element != type)
            cf_die(at, "V: expected a mutable array of %s", type_name(type));
        VValue array = local_value(p, id);
        v_advance(&p->lex);
        v_advance(&p->lex);
        VValue index = subscript_expression(p, at);
        expect(p, ']', "']' after mutable array element");
        check_index_bounds(p, array, index, at);
        address = element_address(p, array, index);
    } else if (enum_type(type) && kind(p) == V_NAME && peek(p) == '[') {
        VValue value = expression(p, 1);
        if (!value.scalar_address || type != value.type)
            cf_die(at, "V: mut argument must be a mutable variable of type %s", type_name(type));
        address = (VValue){.type = VT_POINTER, .wire = value.scalar_address - 1};
    } else {
        VToken name = expect(p, V_NAME, "a mutable argument variable");
        int index = find_local(p, name.text);
        const VLocal *local = index < 0 ? NULL : &p->locals[index];
        if (local && local->mutable && pointer_type(local->type) &&
            pointer_types.data[underlying(local->type) - VT_POINTER_BASE].pointee == type) {
            address = local_value(p, index);
            guard_or_panic(p, address.wire, "nil mutable argument");
        } else if (!local || !local->mutable || local->type != type)
            cf_die(at, "V: mut argument must be a mutable variable of type %s", type_name(type));
        else if (local->element_ref) address = read_slot(p, VT_POINTER, index);
        else if (underlying(type) == VT_STRING) address = address_string_local(p, (uint16_t)index, at);
        else if (c_pointer(type) && local->scalar_address_slot) address = address_scalar_local(p, local, at);
        else if (local->scalar_offset) address = scalar_local_address(p, local);
        else cf_die(at, "V: mut argument requires addressable storage");
    }
    for (unsigned i = 0; i < groups; i++) expect(p, ')', "')' after mutable argument");
    address.type = VT_POINTER;
    return address;
}

static VValue call_argument(VParser *p, VType type, bool short_record) {
    unsigned outer = p->pointer_argument_depth;
    bool previous_short = p->short_record_argument;
    VType expected = p->expected_record_reference, target = single_pointer_target(type);
    p->pointer_argument_depth = c_pointer(type) ? p->depth + 1 : 0;
    p->expected_record_reference = record_type(target) ? underlying(target) : VT_VOID;
    p->short_record_argument = short_record;
    VValue value = typed_expression(p, 1, type);
    p->pointer_argument_depth = outer;
    p->expected_record_reference = expected;
    p->short_record_argument = previous_short;
    return value;
}

static bool slice_path(VLexer path);
#include "borrowing.inc"

static VValue slice_value(VParser *p, VValue array, VValue start, VValue end, VValue length,
                          bool to_end, bool copy_fixed, int at);

/* Evaluate a spread once, then fill the remaining fixed parameters
 * in order. A reflected method may have no remaining slots. */
static void spread_fixed_arguments(VParser *p, const VType *params, uint8_t first, uint8_t count,
                                   VParameterMask mutable, const VFunction *fn, VValue *args, int at,
                                   bool reflected, bool variadic) {
    VValue list = expression(p, 1);
    if (!array_type(list.type)) cf_die(at, "V: a spread requires an array");
    take(p, ',');
    expect(p, ')', "')' after spread");
    if (first == count) return;
    VValue needed = constant(p, VT_INT, count - first);
    VValue length = array_length(p, list);
    guard_or_panic(p, compare(p, CC_GE, length, needed).wire, "too few elements in argument spread");
    for (uint8_t i = first; i < count; i++) {
        if (parameter_bit(mutable, i) || (fn && parameter_bit(fn->shared_params, i)))
            cf_die(at, "V: a spread cannot supply a mutable or shared argument");
        VValue item = load_element(p, list, constant(p, VT_INT, i - first));
        VType type = underlying(params[i]);
        if (sum_type(item.type) && !sum_type(type)) {
            const VRecord *sum = record_of(item.type);
            int variant = sum_variant_index(sum, params[i], (CfStr){0});
            if (variant < 0) cf_die(at, "V: spread element has no %s variant", type_name(params[i]));
            VValue tag = load_field(p, item, &sum_tag_field);
            guard_or_panic(p, compare(p, CC_EQ, tag, constant(p, VT_INT, variant)).wire, "wrong variant in argument spread");
            item = load_field(p, item, &sum->fields[variant]);
        }
        bool convert = reflected || p->bindings;
        if (convert && underlying(item.type) == VT_STRING && (integer_width(type) || floating(type) || type == VT_BOOL)) {
            VToken method = {cf_str_cstr(type == VT_USIZE ? "u64" : type_name(type)), V_NAME, at};
            int id = register_vlib_function(p, VT_STRING, method);
            if (id < 0 || functions[id].param_count != 1)
                cf_die(at, "V: cannot convert a spread string to %s", type_name(type));
            item = invoke_function(p, id, &item, at);
        }
        if (convert && type == VT_STRING && (integer_width(item.type) || floating(item.type) || item.type == VT_BOOL))
            item = interpolated_value(p, item, at);
        args[i] = snapshot_array_value(p, coerce(p, params[i], item, at, convert && floating(item.type) && integer_width(type)));
    }
    if (variadic) {
        /* A spread of []T rows supplies an entire ...T argument in the
         * next row. A flat spread supplies the remaining elements. */
        VValue tail;
        if (underlying(array_of(list.type).element) == underlying(params[count])) {
            guard_or_panic(p, compare(p, CC_GT, length, needed).wire, "too few elements in argument spread");
            tail = load_element(p, list, needed);
        } else {
            tail = slice_value(p, list, needed, length, length, true, true, at);
        }
        args[count] = coerce(p, params[count], tail, at, false);
    }
}

typedef enum { V_CALL_DIRECT, V_CALL_REFLECTED, V_CALL_SPAWN } VCallMode;

static VValue scalar_reference_copy(VParser *p, VValue value, VType type, int at) {
    VValue size = constant(p, VT_USIZE, cf_type_size(abi_type(value.type)));
    VValue cell = allocate_application(p, size, 8, "scalar reference arguments", at);
    store_field(p, cell, &(VField){.type = value.type}, value);
    cell.type = type;
    return cell;
}

static VValue reference_argument(VParser *p, VType type, VValue value, int id, int at) {
    /* A voidptr already supplies a raw address, including C's void **. */
    if (underlying(type) == underlying(value.type) || underlying(value.type) == VT_POINTER) return value;
    VType pointee = scalar_pointer_target(type);
    if (!pointee) return value;
    if (pointee != value.type) {
        value = reference_argument(p, pointee, value, id, at);
        if (value.type != pointee) return value;
    } else if (id >= 0 && p->locals[id].type == value.type) {
        const VLocal *local = &p->locals[id];
        if (local->scalar_address_slot || local->element_ref) {
            VValue address = local->element_ref ? read_slot(p, VT_POINTER, id) : address_scalar_local(p, local, at);
            address.type = type;
            return address;
        }
    }
    return scalar_reference_copy(p, value, type, at);
}

/* Use the embedded field's actual offset, including non-leading and
 * nested bases. A reference into a borrowed record must keep its identity. */
static VValue embedded_argument(VParser *p, VValue value, VType type, int at) {
    VType source = method_receiver_type(value.type);
    VType target = method_receiver_type(type);
    if (!record_type(source) || !record_type(target) || underlying(source) == underlying(target))
        return value;
    const VRecord *record = record_of(target);
    CfStr name = record->generic && !alias_type(target) ? generic_records.data[record->generic - 1].name :
                                                        cf_str_cstr(type_name(target));
    VField field;
    if (!select_field(record_of(source), (VToken){name, V_NAME, at}, &field) ||
        !field.embedded || field.type != target) return value;
    bool reference = source != value.type;
    if (reference) guard_or_panic(p, value.wire, "cannot access a nil embedded struct");
    VValue base = load_field(p, value, &field);
    base.addressable_record = reference || value.addressable_record;
    base.stable_record = reference || value.stable_record;
    return base;
}

static void argument_separator(VParser *p) {
    if (kind(p) != ')' && !take(p, ',') && !p->lex.newline_before)
        cf_die(line(p), "V: expected ',' between arguments");
}

static void parse_call_arguments(VParser *p, const VType *params, uint8_t first, uint8_t count,
                                 VParameterMask mutable_params, bool variadic, VValue args[MAX_CALL_ARGS],
                                 const VFunction *function, VCallMode mode) {
    bool reflected = mode == V_CALL_REFLECTED;
    /* A spawned call can outlive the caller even if the worker only reads fields. */
    const VFunction *borrow = mode == V_CALL_SPAWN ? NULL : function;
    uint8_t fixed = count - variadic;
    bool pending_fields = false;
    for (uint8_t i = first; i < fixed; i++) {
        VType type = params[i];
        bool mutable = parameter_bit(mutable_params, i);
        bool shared = function && parameter_bit(function->shared_params, i);
        bool optional = !mutable && !shared && option_type(type);
        VRecord *options = !mutable && !shared ? argument_record(type) : NULL;
        if (i > first && !pending_fields) argument_separator(p);
        int at = line(p);
        if (take(p, V_INCLUSIVE)) {
            spread_fixed_arguments(p, params, i, fixed, mutable_params, function, args, at, reflected, variadic);
            return;
        }
        bool named = word_token(token(p)) && peek(p) == ':';
        /* Keep the same field list pending while filling skipped options
         * before the trailing @[params] argument. */
        if (optional && named && i + 1 < count) {
            VRecord *last = argument_record(params[count - 1]);
            pending_fields = last && last->params;
        }
        if (optional && (kind(p) == ')' || (pending_fields && i + 1 < count))) {
            args[i] = pack_option(p, type, (VValue){.type = VT_NONE}, at);
            continue;
        }
        if (pending_fields && i + 1 < count)
            cf_die(at, "V: cannot omit a required argument before named fields");
        if (options && (named || (i + 1 == count && options->params && kind(p) == ')'))) {
            args[i] = named_record_argument(p, type, options, at);
            continue;
        }
        if (shared) {
            if (!shared_modifier(p)) cf_die(at, "V: shared parameter requires a shared argument");
            v_advance(&p->lex);
            VToken name = expect(p, V_NAME, "a shared argument");
            int id = find_local(p, name.text);
            if (id < 0 || !p->locals[id].shared || p->locals[id].type != type)
                cf_die(at, "V: expected a shared %s", type_name(type));
            args[i] = read_slot(p, uses_mutable_cell(type) ? VT_POINTER : type, id);
            args[i].stable_record = true;
            continue;
        }
        bool marked_mutable = take(p, V_MUT);
        if (marked_mutable != mutable)
            cf_die(at, mutable ? "V: mutable parameter requires a mut argument" :
                                 "V: mut argument requires a mutable parameter");
        if (mutable && !c_pointer(type)) take(p, '&');
        if (mutable && (uses_mutable_cell(type) || kind(p) == '*')) {
            args[i] = mutable_cell_argument(p, type, at);
            if (!uses_mutable_cell(type)) args[i].type = type;
            continue;
        }
        bool reference = string_reference(type);
        VToken argument = token(p);
        int next = peek(p);
        VType payload = mutable && option_type(type) ? record_of(type)->fields[0].type : VT_VOID;
        if (payload && uses_mutable_cell(payload) && argument.kind == V_NAME && (next == ',' || next == ')')) {
            int id = find_local(p, argument.text);
            if (id >= 0 && p->locals[id].type == payload) {
                args[i] = borrow_option_payload(p, type, mutable_cell_argument(p, payload, at));
                continue;
            }
        }
        bool short_record = argument.kind == '&' && !mutable && short_record_borrow(p, borrow, i, 0);
        VValue value = call_argument(p, type, short_record);
        if (!tuple_type(type) && tuple_type(value.type) && fixed - i > 1) {
            const VRecord *tuple = record_of(value.type);
            if (tuple->field_count > (unsigned)(fixed - i)) cf_die(at, "V: too many arguments from tuple");
            for (uint32_t j = 0; j < tuple->field_count; j++) {
                if (j) i++;
                if (parameter_bit(mutable_params, i) || (function && parameter_bit(function->shared_params, i)))
                    cf_die(at, "V: a tuple cannot supply mutable or shared arguments");
                VValue item = load_field(p, value, &tuple->fields[j]);
                args[i] = snapshot_array_value(p, coerce(p, params[i], item, at, false));
            }
            continue;
        }
        if (mutable && comptime_struct_type(type) &&
            (underlying(value.type) == VT_POINTER || value.type == VT_NIL)) {
            value.type = type;
            value.writable = value.addressable_record = true;
        }
        if (!mutable) value = embedded_argument(p, value, type, at);
        if (!mutable && type == VT_POINTER) value = void_pointer_argument(p, value, false, at);
        VType target = array_pointer_target(type), source = array_pointer_target(value.type);
        if (!mutable && argument.kind == V_RAWSTRING && underlying(value.type) == VT_STRING &&
            byte_pointer(type) && g_cf.nodes[value.wire].op == OP_STR_ADDR) {
            value.type = type;
        } else if (!mutable && target && source && !array_of(target).length && array_of(source).length &&
            underlying(array_of(target).element) == underlying(array_of(source).element)) {
            value.type = type;
        } else if (reference && underlying(value.type) == VT_STRING) {
            bool single = next == ',' || next == ')';
            if (argument.kind == V_STRING && single)
                cf_die(at, "V: a string literal cannot be passed by reference");
            if (value.string_binding == V_STRING_MEMBER) {
                if (!value.string_address || !short_string_borrow(borrow, i))
                    cf_die(at, "V: a string field or array element needs a short borrowing parameter");
                value.wire = value.string_address - 1;
                value.type = type;
            } else if (value.string_binding) {
                value = address_string_local(p, value.string_binding - 1, at);
            } else {
                const VGlobal *global = argument.kind == V_NAME && single
                    ? visible_global(p, argument.text) : NULL;
                value = global ? global_address(p, global) : allocate_string_reference(p, value, type, at);
                value.type = type;
            }
        } else if (underlying(type) == VT_STRING && string_reference(value.type) && argument.kind != '&') {
            guard_or_panic(p, value.wire, "cannot pass a nil string reference as a string");
            value = read_string_reference(p, value, type);
        } else if (!mutable && value.type && scalar_pointer_target(type) &&
                   ((function && parameter_bit(function->reference_params, i)) ||
                    (argument.kind == V_NAME && (next == ',' || next == ')') && find_local(p, argument.text) < 0 &&
                     find_constant(current_module(p), argument.text)))) {
            int id = argument.kind == V_NAME && (next == ',' || next == ')')
                ? find_local(p, argument.text) : -1;
            value = record_type(value.type) ? retain_record_reference(p, type, value, at)
                                            : reference_argument(p, type, value, id, at);
        } else if (!mutable && array_reference_argument(target, value.type)) {
            if (!short_record_borrow(p, borrow, i, 0))
                value = transfer_array(p, value, application_allocations(p, at), V_RECORD_TRANSFER, true);
            value.type = type;
        } else if (!mutable && record_type(value.type) && !option_type(value.type) &&
                   underlying(single_pointer_target(type)) == underlying(value.type)) {
            /* A borrowed receiver already denotes the caller's struct. Copying
             * it here would give each worker a separate object. */
            if (!value.addressable_record && !value.stable_record && !short_record_borrow(p, borrow, i, 0))
                value = retain_record_storage(p, value, at);
            value.type = type;
        }
        if (reflected && mutable && record_type(type) && type != value.type) {
            if (single_pointer_target(value.type) == type) {
                guard_or_panic(p, value.wire, "cannot pass a nil mutable reference");
                value.type = type;
            } else if (record_type(value.type) && value.writable) {
                value = embedded_argument(p, value, type, at);
            }
        }
        /* A temporary option must refer to the caller's mutable header.
         * Appending through the guard updates it even when the data moves. */
        if (payload == value.type && array_type(value.type)) value = mutable_argument(p, value);
        if (array_reference_argument(array_pointer_target(payload), value.type)) {
            value = mutable_argument(p, value);
            value.type = payload;
            args[i] = pack_option(p, type, value, at);
        } else if (payload == value.type && record_type(payload) && record_of(payload)->size && value.writable) {
            args[i] = borrow_option_payload(p, type, value);
        } else if (single_pointer_target(payload) == value.type && record_type(value.type) && value.writable) {
            value.type = payload;
            args[i] = pack_option(p, type, value, at);
        } else if (mutable && array_type(type) && !array_of(type).length && array_type(value.type) &&
            array_of(value.type).length && underlying(array_of(type).element) == underlying(array_of(value.type).element)) {
            /* The temporary header shares the fixed backing for element writes. */
            p->array_scope_used = true;
            args[i] = new_array_binding(p, value, p->array_scope);
            args[i].type = type;
            args[i].writable = value.writable;
        } else if (mutable && interface_type(type) && record_type(value.type) && !interface_type(value.type) && value.writable) {
            if (!value.stable_record && !short_record_borrow(p, borrow, i, 0))
                cf_die(at, "V: mutable interface conversion requires a stable record or a short borrowing parameter");
            args[i] = pack_interface(p, type, value, at, true);
        } else {
            args[i] = coerce(p, type, value, at, false);
        }
        if (mutable) {
            bool temporary = record_type(type) && ((argument.kind == V_NAME && next == '{') ||
                argument.kind == V_UNSAFE || (option_type(type) && !option_type(value.type)));
            if (!args[i].writable && !temporary && !(record_type(type) && value.reference_result))
                cf_die(at, "V: mut argument must be a mutable variable or a struct reference returned by a call");
            args[i].boxed_argument = interface_type(type) && !interface_type(value.type) &&
                !interface_type(single_pointer_target(value.type)) &&
                (record_type(value.type) || record_type(single_pointer_target(value.type)));
            args[i] = mutable_argument(p, args[i]);
        } else if (record_type(type) && (i + 1 < fixed || variadic)) {
            /* A later argument may mutate the original before the callee starts. */
            args[i] = snapshot_record(p, args[i]);
        } else if (function && array_type(type) &&
                   underlying(type) == underlying(returned_array_target(function->result))) {
            /* A value parameter can return its own header while sharing the caller's data. */
            args[i] = new_array_binding(p, args[i], p->array_scope);
            p->array_scope_used = true;
        } else {
            args[i] = snapshot_array_value(p, args[i]);
        }
    }
    if (reflected && !variadic && (first == fixed || (kind(p) == ',' && peek(p) == V_INCLUSIVE))) {
        if (first != fixed) v_advance(&p->lex);
        if (take(p, V_INCLUSIVE)) {
            spread_fixed_arguments(p, params, fixed, fixed, mutable_params, function, args, line(p), true, false);
            return;
        }
    }
    if (variadic) {
        if (fixed > first) argument_separator(p);
        args[fixed] = parse_variadic_args(p, params[fixed]);
    }
    expect(p, ')', "')' after function arguments");
}

static void parse_args(VParser *p, const VType *params, uint8_t first, uint8_t count, VParameterMask mutable_params,
                       bool variadic, VValue args[MAX_CALL_ARGS]) {
    parse_call_arguments(p, params, first, count, mutable_params, variadic, args, NULL, V_CALL_DIRECT);
}

static VValue borrowed_receiver(VParser *p, VValue value, const VFunction *method, int at) {
    VType type = method->params[0];
    if (value.type != type && alias_type(method->receiver) && uses_mutable_cell(method->receiver) &&
        single_pointer_target(value.type) != method->receiver) {
        if (!value.scalar_address) return scalar_reference_copy(p, value, type, at);
        value.wire = value.scalar_address - 1;
    }
    value.type = type;
    return value;
}

static VValue mutable_receiver(VParser *p, VValue receiver, VType type, int at) {
    if (!receiver.writable) cf_die(at, "V: method requires a mutable receiver");
    if (!uses_mutable_cell(type)) return mutable_argument(p, receiver);
    if (!receiver.scalar_address) cf_die(at, "V: mutable receiver requires addressable storage");
    return (VValue){.type = VT_POINTER, .wire = receiver.scalar_address - 1};
}

static VValue parse_function_call(VParser *p, int id, const VValue *receiver, bool reflected) {
    const VFunction *function = &functions[id];
    uint32_t first_arg = g_cf.node_count;
    int at = line(p);
    VValue args[MAX_CALL_ARGS];
    if (receiver) {
        if (parameter_bit(function->shared_params, 0) && !receiver->shared)
            cf_die(at, "V: method requires a shared receiver");
        args[0] = *receiver;
        if (parameter_bit(function->mutable_params, 0))
            args[0] = mutable_receiver(p, *receiver, function->receiver, at);
        else if (!function->borrow_receiver && record_type(receiver->type) && function->param_count > 1)
            args[0] = snapshot_record(p, *receiver);
        if (function->releases_receiver && !receiver->record_reference && !receiver->addressable_record &&
            !receiver->stable_record && !pointer_type(receiver->type) && !record_of(function->receiver)->heap)
            args[0] = retain_record_storage(p, args[0], at);
        if (function->borrow_receiver) args[0] = borrowed_receiver(p, args[0], function, at);
    }
    bool stderr_print = !receiver && function->param_count == 1 && function->params[0] == VT_STRING &&
        p->program->files[function->file].module == V_BUILTIN_NAMESPACE &&
        (cf_str_eq(function->name, CF_STR_LIT("eprint")) || cf_str_eq(function->name, CF_STR_LIT("eprintln")));
    if (stderr_print) {
        VValue value = expression(p, 1);
        args[0] = interpolated_value(p, value, at);
        expect(p, ')', "')' after print argument");
    } else {
        parse_call_arguments(p, function->params, receiver ? 1 : 0, function->param_count,
                             function->mutable_params, function->variadic, args, function,
                             reflected ? V_CALL_REFLECTED : V_CALL_DIRECT);
    }
    VValue value = invoke_function(p, id, args, at);
    /* A disabled call still checks its arguments, including their types. */
    if (function->inactive) {
        g_cf.node_count = first_arg;
        return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
    }
    return temporary_sum_receiver(p, value);
}

static VValue parse_function_args(VParser *p, int id, const VValue *receiver) {
    return parse_function_call(p, id, receiver, false);
}

static VValue parse_callback_args(VParser *p, VValue callable, int at) {
    if (!callback_type(callable.type))
        callable = narrow_variant_value(p, narrow_option_member(p, callable), at);
    if (!callback_type(callable.type)) cf_die(at, "V: value is not a function");
    /* Parsing a nested function literal in an argument may grow the type table. */
    VCallback signature = *callback_of(callable.type);
    VValue args[MAX_CALL_ARGS];
    parse_args(p, signature.params, 0, signature.count, signature.mutable_params, signature.variadic, args);
    VValue result = invoke_v_callback(p, callable, signature.result, args, signature.count);
    return temporary_sum_receiver(p, result);
}

static VValue interface_method_code(VParser *p, VValue receiver, const VField *method) {
    VValue tag = load_field(p, receiver, &sum_tag_field);
    guard_or_panic(p, tag.wire, "cannot call a method on an empty interface");
    if (!p->unsafe) {
        VField safety = interface_method_safety(method);
        VValue unsafe_call = load_field(p, receiver, &safety);
        uint16_t valid = compare(p, CC_EQ, unsafe_call, constant(p, VT_BOOL, 0)).wire;
        guard_or_panic(p, valid, "calling this interface implementation requires unsafe");
    }
    return load_field(p, receiver, method);
}

static VValue parse_interface_method(VParser *p, VValue receiver, VToken name) {
    const VRecord *interface = record_of(receiver.type);
    int index = field_index(interface, name.text);
    if (index < 0) cf_die(name.line, "V: unknown method '%.*s' on '%s'", CF_STR_FMT(name.text), interface->name);
    const VField *method = &interface->fields[index];
    if (method->mutable && !receiver.writable) cf_die(name.line, "V: method requires a mutable receiver");
    if (method->unsafe_call && !p->unsafe)
        cf_die(name.line, "V: calling this interface method requires unsafe");
    VCallback signature = *callback_of(method->type);
    VValue args[MAX_CALL_ARGS];
    args[0] = interface_receiver(p, receiver, method);
    parse_args(p, signature.params, 1, signature.count, signature.mutable_params, signature.variadic, args);
    VValue callable = interface_method_code(p, receiver, method);
    VValue result = invoke(p, OP_CALL_IND, callable.wire, signature.result, args, signature.count);
    return temporary_sum_receiver(p, result);
}

static VType function_reference_type(VParser *p, int id, VToken name) {
    const VFunction *function = &functions[id];
    if (id == g_cf.main_core_id || function->unsafe_call)
        cf_die(name.line, "V: cannot take this function as a callback");
    if (p->program->files[function->file].module != current_module(p) && !function->public)
        cf_die(name.line, "V: function '%.*s' is private", CF_STR_FMT(name.text));
    report_deprecation(p, function, name.line);
    return callback_tag(function->result, function->params, function->param_count,
                        function->mutable_params, function->variadic, name.line);
}

static VValue function_reference(VParser *p, int id, VToken name) {
    VType type = function_reference_type(p, id, name);
    return (VValue){.type = type, .wire = emit(p, OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, id)};
}

static VValue method_value(VParser *p, VValue receiver, VToken name, int id, bool reference) {
    if (id < 0) id = find_method(p, receiver, name, false);
    if (id < 0 && vlib_scalar_receiver(underlying(receiver.type)))
        id = register_vlib_function(p, underlying(receiver.type), name);
    if (id < 0 && !record_type(receiver.type)) return (VValue){0};
    if (id < 0) {
        VEmbeddedMethod promoted = find_embedded_method(p, receiver.type, name);
        if (promoted.ambiguous)
            cf_die(name.line, "V: ambiguous embedded method '%.*s'", CF_STR_FMT(name.text));
        id = promoted.function;
        if (id < 0) return (VValue){0};
        receiver = embedded_method_receiver(p, receiver, promoted, name.line);
    }
    const VFunction *method = &functions[id];
    if (method->inactive || parameter_bit(method->shared_params, 0))
        cf_die(name.line, "V: unsupported bound method receiver");
    if (parameter_bit(method->mutable_params, 0)) {
        receiver = mutable_receiver(p, receiver, method->receiver, name.line);
    } else if (method->borrow_receiver) {
        receiver = borrowed_receiver(p, receiver, method, name.line);
    } else if (record_type(receiver.type)) {
        receiver = retain_record_storage(p, receiver, name.line);
    }
    VValue code = function_reference(p, id, name);
    VType expected = expected_expression_type(p);
    if (method->borrow_receiver && callback_type(expected)) {
        const VCallback *signature = callback_of(expected);
        if (signature->count == method->param_count && signature->params[0] == VT_POINTER) {
            VCallback unbound = *callback_of(code.type);
            unbound.params[0] = VT_POINTER;
            code.type = callback_tag(unbound.result, unbound.params, unbound.count, unbound.mutable_params,
                                     unbound.variadic, name.line);
            return code;
        }
    }
    VValue callback = bind_method(p, receiver, code, name.line);
    callback.local_method = !reference && parameter_bit(method->mutable_params, 0) &&
                            (!record_type(receiver.type) || !record_of(receiver.type)->heap);
    return callback;
}

static int lookup_static_method(VParser *p, uint16_t module, CfStr owner, VToken name, bool generic) {
    int id = generic ? -1 : find_qualified_function(p, module, name.text, VT_VOID, owner);
    if (id < 0 && (generic || kind(p) == '('))
        id = specialize_qualified_function(p, module, name, VT_VOID, owner, generic, VT_VOID);
    return id;
}

static int find_static_method(VParser *p, uint16_t module, VToken owner, VToken name, bool generic) {
    int id = lookup_static_method(p, module, owner.text, name, generic);
    if (id < 0) {
        /* Prefer methods declared on the alias, then try the original record. */
        VType alias = accessible_alias(p, module, owner);
        if (record_type(alias)) {
            const VRecord *record = record_of(alias);
            module = record->module;
            id = lookup_static_method(p, module, cf_str_cstr(record->name), name, generic);
        }
    }
    if (id >= 0 && module != current_module(p) && !functions[id].public)
        cf_die(name.line, "V: method '%.*s' is private", CF_STR_FMT(name.text));
    return id;
}

static uint64_t flag_enum_mask(VType type) {
    const VNamedType *enumeration = enum_definition(type);
    uint64_t mask = 0;
    for (size_t i = 0; i < enumeration->enum_count; i++)
        mask |= (uint64_t)enum_members.data[enumeration->enum_first + i].value;
    return mask & (UINT64_MAX >> (64 - integer_width(underlying(type))));
}

static VValue enum_reference_value(VParser *p, VValue value, VType target) {
    if (!p->unsafe) guard_or_panic(p, value.wire, "cannot dereference a nil enum reference");
    VValue result = load_field(p, value, &(VField){.type = target});
    if (value.writable) result.scalar_address = value.wire + 1;
    return result;
}

static VValue convert_enum_member(VParser *p, VType type, bool option, int at) {
    expect(p, '(', "'(' after enum conversion");
    VValue input = expression(p, 1);
    expect(p, ')', "')' after enum conversion argument");
    bool string = underlying(input.type) == VT_STRING;
    if (!string && (option || !integer_width(numeric_base(input.type))))
        cf_die(at, "V: enum conversion requires %s", option ? "a string" : "an integer or a string");
    if (string) input.type = VT_STRING;
    else input = coerce(p, VT_USIZE, input, at, true);

    VValue result = option ? new_record(p, option_tag(p, type, at)) : new_result(p, result_tag(type, at));
    const VNamedType *enumeration = enum_definition(type);
    bool mask = enumeration->flag_enum && !string;
    uint32_t matched = label(p), done = label(p);
    if (enumeration->flag_enum && string && !option) {
        /* Flag.from('') denotes the empty set. from_string only accepts names. */
        store_result_payload(p, result, constant(p, type, 0));
        branch(p, OP_BRZ, collection_length(p, input, at).wire, matched);
    }
    if (mask) {
        uint32_t invalid = label(p);
        VValue extra = {.type = VT_USIZE, .wire = op(p, OP_AND, input.wire,
                    constant(p, VT_USIZE, (int64_t)~flag_enum_mask(type)).wire)};
        branch(p, OP_BRNZ, extra.wire, invalid);
        input.type = type;
        store_result_payload(p, result, input);
        jump(p, matched);
        mark(p, invalid);
    }
    for (size_t i = 0; !mask && i < enumeration->enum_count; i++) {
        const VEnumMember *member = &enum_members.data[enumeration->enum_first + i];
        VValue expected = string ? literal(p, v_store_string_text(member->name, at))
                                : constant(p, VT_USIZE, member->value);
        uint32_t next = label(p);
        branch(p, OP_BRZ, compare(p, CC_EQ, input, expected).wire, next);
        VValue value = constant(p, type, member->value);
        if (option) store_field(p, result, &record_of(result.type)->fields[0], value);
        else store_result_payload(p, result, value);
        jump(p, matched);
        mark(p, next);
    }
    if (option) {
        store_field(p, result, &sum_tag_field, constant(p, VT_INT, 0));
    } else {
        VValue error = message_error(p, string_constant(p, "invalid value"), constant(p, VT_INT, 0), at);
        store_field(p, result, &result_error_field, error);
    }
    jump(p, done);
    mark(p, matched);
    if (option) store_field(p, result, &sum_tag_field, constant(p, VT_INT, 1));
    else store_field(p, result, &result_error_field, constant(p, VT_ERROR, 0));
    mark(p, done);
    return result;
}

static VValue parse_type_member(VParser *p, uint16_t module, VToken owner) {
    VToken name = expect_member_name(p, "a type member name");
    bool generic = type_application_followed_by(p->lex, '(');
    bool call = generic || (kind(p) == '(' && line(p) == name.line);
    VType type = find_alias(module, owner.text);
    if (!call && enum_type(type)) {
        const VEnumMember *member = lookup_enum_member(type, name.text);
        if (member) {
            accessible_alias(p, module, owner);
            return constant(p, type, member->value);
        }
    }
    int id = find_static_method(p, module, owner, name, generic);
    if (id < 0 && !call) {
        if (module == V_BUILTIN_NAMESPACE && builtin_type(owner) == VT_STRING) {
            id = register_vlib_function(p, VT_STRING, name);
            if (id >= 0) id = string_abi_variant(id, 0, name.line);
        } else {
            VType receiver = named_type(p, module, owner);
            if (record_type(receiver)) id = find_method(p, (VValue){.type = receiver}, name, false);
        }
    }
    if (id < 0) {
        if (kind(p) == '(' && flag_enum_type(type) && cf_str_eq(name.text, CF_STR_LIT("zero"))) {
            accessible_alias(p, module, owner);
            v_advance(&p->lex);
            expect(p, ')', "')' after zero");
            return constant(p, type, 0);
        }
        bool from_string = cf_str_eq(name.text, CF_STR_LIT("from_string"));
        if (kind(p) == '(' && enum_type(type) && (from_string || cf_str_eq(name.text, CF_STR_LIT("from")))) {
            accessible_alias(p, module, owner);
            return convert_enum_member(p, type, from_string, name.line);
        }
        if (enum_type(type) && !call) find_enum_member(type, name);
        cf_die(name.line, "V: unknown static method '%.*s.%.*s'", CF_STR_FMT(owner.text), CF_STR_FMT(name.text));
    }
    if (take(p, '(')) return parse_function_args(p, id, NULL);
    return function_reference(p, id, name);
}

static bool take_wide_integer_literal(VParser *p, VType type, int64_t *value);

static VValue cast_operand(VParser *p, VType type) {
    if (c_pointer(type) && kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("nil")) &&
        v_is_c_file(p->program->files[p->file].path)) {
        v_advance(&p->lex);
        return constant(p, VT_NIL, 0);
    }
    if (record_type(type) && record_of(type)->anonymous_source && (kind(p) == V_STRUCT || kind(p) == V_UNION))
        return typed_expression(p, 1, type);
    if (array_type(type) && kind(p) == '[' && peek(p) == ']')
        return typed_expression(p, 1, type);
    if (array_type(type) && kind(p) == '[') {
        VLexer after = p->lex;
        if (v_skip_group(&after, '[')) {
            if (after.token.kind == '!') v_advance(&after);
            if (after.token.kind == ')') return array_literal(p, type);
        }
    }
    unsigned outer = p->pointer_argument_depth;
    if (outer == p->depth && c_pointer(type)) p->pointer_argument_depth = p->depth + 1;
    VValue value = type == VT_POINTER ? typed_expression(p, 1, type) : expression(p, 1);
    p->pointer_argument_depth = outer;
    return value;
}

static bool take_int128_literal(VParser *p, VType type, __uint128_t *bits);

static VValue parse_cast(VParser *p, VToken name, VType type) {
    int64_t literal;
    __uint128_t bits;
    if (int128_type(type) && take_int128_literal(p, type, &bits)) {
        expect(p, ')', "')' after cast operand");
        return int128_literal(p, type, bits);
    }
    if (take_wide_integer_literal(p, underlying(type), &literal)) {
        expect(p, ')', "')' after cast operand");
        VValue integer = constant(p, type, literal);
        integer.numeric_spelling = name.text;
        return integer;
    }
    VValue value = cast_operand(p, type);
    expect(p, ')', "')' after cast operand");
    VType fixed = array_pointer_target(value.type);
    if (type == VT_POINTER && fixed && array_of(fixed).length) {
        /* A V fixed array starts at its first element. The descriptor is
         * private to the frontend, so expose only the backing storage. */
        uint16_t slot = typed_slot(p, VT_POINTER);
        uint32_t done = label(p);
        write_slot(p, slot, constant(p, VT_POINTER, 0));
        branch(p, OP_BRZ, value.wire, done);
        write_slot(p, slot, (VValue){.type = VT_POINTER, .wire = array_data(p, value)});
        mark(p, done);
        return read_slot(p, VT_POINTER, slot);
    }
    if (underlying(value.type) == VT_ARRAY_VIEW && array_type(type) && !array_of(type).length) {
        if (!p->unsafe) cf_die(name.line, "V: casting an array descriptor requires unsafe");
        VValue size = load_field(p, value, &(VField){.type = VT_INT, .offset = V_ARRAY_ELEMENT_SIZE});
        VValue stride = constant(p, VT_INT, element_stride(array_of(type).element));
        guard_or_panic(p, compare(p, CC_EQ, size, stride).wire, "array element size mismatch");
        value.type = type;
        return value;
    }
    value.enum_slot = value.scalar_address = 0;
    value.untyped_float = false;
    value.untyped_integer = false;
    value.numeric_literal = false;
    value.failure = false;
    value = coerce(p, type, value, name.line, true);
    if (integer_width(type)) value.numeric_spelling = name.text;
    return value;
}

static VType call_cast_type(VParser *p, VToken name, uint16_t module) {
    bool local = module == current_module(p);
    VType cast = local ? bound_type(p, name.text) : VT_VOID;
    if (!cast && local) cast = builtin_type(name);
    bool builtin_cast = cast == VT_INT || cast == VT_I32 || cast == VT_I64 || narrow_integer(cast) || unsigned_word(cast) || cast == VT_USIZE ||
                        cast == VT_POINTER || cast == VT_C_STRING || byte_pointer(cast) ||
                        cast == VT_STRING || cast == VT_BOOL || cast == VT_ERROR || floating(cast);
    if (!builtin_cast && !cast)
        cast = local ? unqualified_alias(p, name) : accessible_alias(p, module, name);
    if (!cast) {
        VRecord *record = local ? unqualified_record(p, name) : accessible_record(p, module, name);
        if (record) {
            if (record->module == V_BUILTIN_NAMESPACE) layout_record(p, record);
            cast = record_tag(record);
        }
    }
    return builtin_cast || alias_type(cast) || record_type(cast) ? cast : VT_VOID;
}

static VValue allocate_raw_bytes(VParser *p, VValue size) {
    VValue zero = constant(p, VT_INT, 0);
    guard_or_panic(p, compare(p, CC_GE, size, zero).wire, "negative allocation size");
    VValue nonempty = compare(p, CC_NE, size, zero);
    VValue one = constant(p, VT_USIZE, 1);
    size.wire = emit(p, OP_MUX, FLAG_PURE, 0, size.wire, one.wire, nonempty.wire, 0);
    size.type = VT_USIZE;
    VValue memory = native_call(p, "malloc", VT_POINTER, &size, 1, 1);
    VValue present = compare(p, CC_NE, memory, constant(p, VT_POINTER, 0));
    guard_or_panic(p, present.wire, "cannot allocate V byte buffer");
    if (has_runtime()) {
        VValue storage = stack_value(p, VT_POINTER, reserve_stack(p, 24, 8));
        store_field(p, storage, &raw_buffer_address, memory);
        store_field(p, storage, &raw_buffer_capacity, size);
        store_field(p, storage, &raw_buffer_adopted, constant(p, VT_BOOL, 0));
        memory.buffer_storage = storage.wire + 1;
    }
    return memory;
}

static VValue parse_malloc_noscan(VParser *p, bool string_buffer, int at) {
    if (!p->unsafe) cf_die(at, "V: malloc_noscan requires unsafe");
    VValue size = typed_expression(p, 1, VT_INT);
    expect(p, ')', "')' after allocation size");
    bool wide = string_buffer && underlying(size.type) == VT_USIZE;
    if (wide) {
        size.type = VT_USIZE;
        guard_or_panic(p, compare(p, CC_LE, size, constant(p, VT_USIZE, INT32_MAX)).wire,
                       "V string buffer is too large");
    }
    size = coerce(p, VT_INT, size, at, wide);
    VValue buffer = allocate_raw_bytes(p, size);
    buffer.type = typed_pointer_tag(VT_BYTE, 1, at);
    return buffer;
}

static VValue parse_vcalloc_heap(VParser *p, int at) {
    if (!p->unsafe) cf_die(at, "V: vcalloc_heap requires unsafe");
    VValue size = typed_expression(p, 1, VT_INT);
    expect(p, ')', "')' after allocation size");
    size = coerce(p, VT_INT, size, at, false);
    VValue buffer = allocate_raw_bytes(p, size);
    /* Heap records created this way have no field initializers: zero the
     * allocation, matching V's vcalloc_heap contract. */
    VValue count = size;
    count.type = VT_USIZE;
    VValue args[] = {buffer, constant(p, VT_INT, 0), count};
    native_call(p, "memset", VT_POINTER, args, 3, 3);
    buffer.type = typed_pointer_tag(VT_BYTE, 1, at);
    return buffer;
}

/* Application allocations are append-only until exit, including across workers. */
static void branch_on_application_address(VParser *p, VValue address, uint32_t found, uint32_t missing, int at) {
    uint32_t loop = label(p);
    VValue head = application_allocations(p, at);
    uint16_t cursor = typed_slot(p, VT_POINTER);
    VValue first = {.type = VT_POINTER, .wire = emit(p, OP_ATOMIC_LD, 0, MEM_I64,
                    head.wire, WIRE_NONE, WIRE_NONE, ATOMIC_ACQUIRE)};
    write_slot(p, cursor, first);
    mark(p, loop);
    VValue allocation = read_slot(p, VT_POINTER, cursor);
    branch(p, OP_BRZ, allocation.wire, missing);
    VValue payload = load_field(p, allocation, &allocation_payload);
    branch(p, OP_BRNZ, compare(p, CC_EQ, payload, address).wire, found);
    write_slot(p, cursor, load_field(p, allocation, &allocation_link));
    jump(p, loop);
}

static VValue free_raw_bytes(VParser *p, int at, const VValue *receiver) {
    if (!p->unsafe) cf_die(at, "V: free requires unsafe");
    const VType params[] = {VT_POINTER};
    VValue args[MAX_CALL_ARGS];
    if (receiver) {
        expect(p, ')', "')' after free");
        args[0] = coerce(p, VT_POINTER, *receiver, at, false);
    } else parse_args(p, params, 0, 1, (VParameterMask){0}, false, args);
    if (args[0].buffer_storage) {
        VValue storage = {.type = VT_POINTER, .wire = args[0].buffer_storage - 1};
        uint32_t unchecked = label(p);
        branch(p, OP_BRZ, storage.wire, unchecked);
        VValue base = load_field(p, storage, &raw_buffer_address);
        VValue adopted = load_field(p, storage, &raw_buffer_adopted);
        VValue nil = constant(p, VT_POINTER, 0);
        uint16_t same = compare(p, CC_EQ, args[0], base).wire;
        guard_or_panic(p, same, "free requires the original allocation address");
        uint16_t owned = compare(p, CC_EQ, adopted, constant(p, VT_BOOL, false)).wire;
        guard_or_panic(p, owned, "cannot free a buffer adopted by a V string");
        store_field(p, storage, &raw_buffer_address, nil);
        mark(p, unchecked);
    }
    if (!has_runtime()) return native_call(p, "free", VT_VOID, args, 1, 1);
    /* Application allocations have an intrusive header and may have alignment
     * padding. Only the owner can release the original malloc address at exit.
     * The shared list is append-only until all exit callbacks have run. */
    uint32_t raw = label(p), done = label(p);
    if (args[0].buffer_storage) branch(p, OP_BRNZ, args[0].buffer_storage - 1, raw);
    branch(p, OP_BRZ, args[0].wire, done);
    branch_on_application_address(p, args[0], done, raw, at);
    mark(p, raw);
    native_call(p, "free", VT_VOID, args, 1, 1);
    mark(p, done);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static VValue parse_memdup(VParser *p, VToken name) {
    int at = name.line;
    if (!p->unsafe) cf_die(at, "V: %.*s requires unsafe", CF_STR_FMT(name.text));
    const VType params[] = {VT_POINTER, VT_INT};
    VValue args[MAX_CALL_ARGS];
    parse_args(p, params, 0, 2, (VParameterMask){0}, false, args);
    VValue source = args[0], size = args[1], zero = constant(p, VT_INT, 0);
    VValue no_copy = compare(p, CC_LE, size, zero);
    VValue present = compare(p, CC_NE, source, constant(p, VT_POINTER, 0));
    guard_or_panic(p, op(p, OP_OR, no_copy.wire, present.wire), "nil memory copy source");
    if (source.buffer_capacity) {
        VValue capacity = {.type = VT_INT, .wire = source.buffer_capacity - 1};
        guard_or_panic(p, compare(p, CC_LE, size, capacity).wire, "memory copy length exceeds buffer size");
    }
    VValue buffer = allocate_raw_bytes(p, size);
    uint32_t empty = label(p), done = label(p);
    branch(p, OP_BRZ, size.wire, empty);
    size.type = VT_USIZE;
    VValue copy[] = {buffer, source, size};
    native_call(p, "memcpy", VT_POINTER, copy, 3, 3);
    jump(p, done);
    mark(p, empty);
    store_field(p, buffer, &(VField){.type = VT_BYTE}, zero);
    mark(p, done);
    return buffer;
}

static VType array_descriptor_type(VType type) {
    VType target = underlying(single_pointer_target(type));
    if (target == VT_ARRAY_VIEW || (array_type(target) && !array_of(target).length)) return target;
    return VT_VOID;
}

static void copy_array_descriptor(VParser *p, VValue to, VType to_type, VValue from, VType from_type, VValue size, int at);

static void check_memory_call(VParser *p, const VValue *pointers, unsigned count, VValue size, uint32_t done) {
    branch(p, OP_BRZ, size.wire, done);
    /* The V builtin wrappers skip null and low addresses. */
    VValue limit = constant(p, VT_USIZE, UINT16_MAX);
    for (unsigned i = 0; i < count; i++) {
        VValue address = {.type = VT_USIZE, .wire = pointers[i].wire};
        branch(p, OP_BRNZ, compare(p, CC_LE, address, limit).wire, done);
    }
    guard_or_panic(p, compare(p, CC_GE, size, constant(p, VT_INT, 0)).wire, "negative byte count");
}

static void check_memory_extent(VParser *p, VValue pointer, VValue size, const char *diagnostic) {
    if (!pointer.buffer_capacity) return;
    VValue capacity = {.type = VT_INT, .wire = pointer.buffer_capacity - 1};
    guard_or_panic(p, compare(p, CC_LE, size, capacity).wire, diagnostic);
}

static VValue copy_raw_bytes(VParser *p, VToken name, const char *symbol) {
    if (!p->unsafe) cf_die(name.line, "V: %.*s requires unsafe", CF_STR_FMT(name.text));
    VValue dest = expression(p, 1);
    expect(p, ',', "',' before memory source");
    VValue source = expression(p, 1);
    expect(p, ',', "',' before byte count");
    VValue size = coerce(p, VT_INT, typed_expression(p, 1, VT_INT), name.line, false);
    expect(p, ')', "')' after byte count");
    VType dest_type = array_descriptor_type(dest.type), source_type = array_descriptor_type(source.type);
    if (!!dest_type != !!source_type)
        cf_die(name.line, "V: array header copies require two array header pointers");
    VValue args[] = {coerce(p, VT_POINTER, dest, name.line, false),
                     coerce(p, VT_POINTER, source, name.line, false), size};

    uint32_t done = label(p);
    check_memory_call(p, args, 2, size, done);
    if (dest_type) {
        copy_array_descriptor(p, args[0], dest_type, args[1], source_type, size, name.line);
    } else {
        check_memory_extent(p, args[0], size, "memory copy length exceeds buffer size");
        check_memory_extent(p, args[1], size, "memory copy length exceeds buffer size");
        args[2].type = VT_USIZE;
        native_call(p, symbol, VT_POINTER, args, 3, 3);
    }
    mark(p, done);
    return args[0];
}

static VValue set_raw_bytes(VParser *p, int at) {
    if (!p->unsafe) cf_die(at, "V: vmemset requires unsafe");
    const VType params[] = {VT_POINTER, VT_INT, VT_INT};
    VValue args[MAX_CALL_ARGS];
    parse_args(p, params, 0, 3, (VParameterMask){0}, false, args);
    uint32_t done = label(p);
    check_memory_call(p, args, 1, args[2], done);
    check_memory_extent(p, args[0], args[2], "memory fill length exceeds buffer size");
    args[2].type = VT_USIZE;
    native_call(p, "memset", VT_POINTER, args, 3, 3);
    mark(p, done);
    return args[0];
}

static VValue compare_raw_bytes(VParser *p, int at) {
    if (!p->unsafe) cf_die(at, "V: vmemcmp requires unsafe");
    const VType params[] = {VT_POINTER, VT_POINTER, VT_INT};
    VValue args[MAX_CALL_ARGS];
    parse_args(p, params, 0, 3, (VParameterMask){0}, false, args);
    uint32_t done = label(p);
    uint16_t result = typed_slot(p, VT_INT);
    write_slot(p, result, constant(p, VT_INT, 0));
    check_memory_call(p, args, 2, args[2], done);
    check_memory_extent(p, args[0], args[2], "memory compare length exceeds buffer size");
    check_memory_extent(p, args[1], args[2], "memory compare length exceeds buffer size");
    args[2].type = VT_USIZE;
    write_slot(p, result, native_call(p, "memcmp", VT_INT, args, 3, 3));
    mark(p, done);
    return read_slot(p, VT_INT, result);
}

static VValue encode_utf32_buffer(VParser *p, VToken name, bool terminate);
static VValue tos_string(VParser *p, int at);
static VValue copy_array_elements(VParser *p, int at);
static VValue parse_typeof_name(VParser *p, int at);
static VValue comptime_default(VParser *p, bool allocate, int at);
static VValue type_name_value(VParser *p, VType type, int at);
static VValue display_type_name(VParser *p, VType type, int at);
static uint32_t v_type_size(VParser *p, VType type, int at);

static unsigned pointer_depth(VType type);

static VType type_or_expression(VParser *p) {
    VLexer after = p->lex;
    VType type = inference_expression(p, &after, 1, 0).type;
    if (!type || after.token.kind != ')') return parse_type(p);
    p->lex = after;
    return type;
}

static bool contains_references(VParser *p, VType type, VType *path, unsigned depth) {
    type = underlying(type);
    if (type == VT_STRING || c_pointer(type) || channel_type(type) || callback_type(type) ||
        map_type(type) || interface_type(type)) return true;
    if (depth == V_MAX_DEPTH) cf_die(line(p), "V: isreftype nesting too deep");
    for (unsigned i = 0; i < depth; i++) if (path[i] == type) return false;
    path[depth++] = type;
    if (result_type(type)) return contains_references(p, result_payload_type(type), path, depth);
    if (array_type(type)) {
        VArrayType array = array_of(type);
        return !array.length || contains_references(p, array.element, path, depth);
    }
    if (!record_type(type)) return false;
    VRecord *record = record_of(type);
    layout_record(p, record);
    for (unsigned i = 0; i < record->field_count; i++)
        if (contains_references(p, record->fields[i].type, path, depth)) return true;
    return false;
}

static VValue is_reference_type(VParser *p, VType type) {
    VType path[V_MAX_DEPTH];
    return constant(p, VT_BOOL, contains_references(p, type, path, 0));
}

static VType parse_return_type(VParser *p);

static VType reflected_type_argument(VParser *p) {
    expect(p, '[', "'[' before reflected type");
    VType type = kind(p) == '!' ? parse_return_type(p) : parse_type(p);
    expect(p, ']', "']' after reflected type");
    expect(p, '(', "'(' after reflected type");
    expect(p, ')', "')' after reflected type");
    return type;
}

static VType comptime_type_property(VType type, VToken member);

/* V exposes builtin type indices as integers. Keep the frontend's private
 * representation for composite types, whose indices are program-specific. */
static int32_t reflected_index(VType type) {
    if (option_type(type)) return reflected_index(record_of(type)->fields[0].type);
    switch (type) {
    case VT_VOID: return 1;
    case VT_POINTER: return 2;
    case VT_C_STRING: return 4;
    case VT_I8: return 5;
    case VT_I16: return 6;
    case VT_I32: return 7;
    case VT_INT: return 8;
    case VT_I64: return 9;
    case VT_BYTE: return 11;
    case VT_U16: return 12;
    case VT_U32: return 13;
    case VT_USIZE: return 14;
    case VT_F32: return 16;
    case VT_F64: return 17;
    case VT_BOOL: return 19;
    case VT_STRING: return 21;
    case VT_RUNE: return 22;
    default: return type < VT_RECORD_BASE ? -(int32_t)type : (int32_t)type;
    }
}

static int32_t reflected_type_id(const VField *field);

static VValue reflected_property(VParser *p, VType type, VToken property) {
    CfStr name = property.text;
    if (sum_type(type) && cf_str_eq(name, CF_STR_LIT("variant_types"))) {
        const VRecord *sum = record_of(type);
        VValue items = reserve_array_literal(p, array_tag(VT_INT, 0, property.line), sum->field_count);
        for (uint32_t i = 0; i < sum->field_count; i++)
            store_array_literal_element(p, items, i, constant(p, VT_INT, reflected_type_id(&sum->fields[i])));
        return items;
    }
    if (cf_str_eq(name, CF_STR_LIT("str")) && take(p, '(')) {
        expect(p, ')', "')' after str");
        return type_name_value(p, type, property.line);
    }
    if (cf_str_eq(name, CF_STR_LIT("name"))) return type_name_value(p, type, property.line);
    if (cf_str_eq(name, CF_STR_LIT("idx")) || cf_str_eq(name, CF_STR_LIT("typ"))) return constant(p, VT_INT, reflected_index(type));
    if (cf_str_eq(name, CF_STR_LIT("indirections"))) return constant(p, VT_INT, pointer_depth(type));
    if (cf_str_eq(name, CF_STR_LIT("unaliased_typ"))) return constant(p, VT_INT, reflected_index(underlying(type)));
    if (cf_str_eq(name, CF_STR_LIT("size"))) return constant(p, VT_INT, v_type_size(p, type, property.line));
    if (array_type(type) && cf_str_eq(name, CF_STR_LIT("element_type")))
        return constant(p, VT_INT, reflected_index(array_of(type).element));
    if (map_type(type) && (cf_str_eq(name, CF_STR_LIT("key_type")) || cf_str_eq(name, CF_STR_LIT("value_type"))))
        return constant(p, VT_INT, reflected_index(array_of(record_of(type)->fields[name.ptr[0] == 'v'].type).element));
    if (cf_str_eq(name, CF_STR_LIT("payload_type")) || cf_str_eq(name, CF_STR_LIT("pointee_type"))) {
        type = comptime_type_property(type, property);
        while (kind(p) == '.') {
            VLexer next = p->lex;
            v_advance(&next);
            if (!cf_str_eq(next.token.text, CF_STR_LIT("pointee_type")) &&
                !cf_str_eq(next.token.text, CF_STR_LIT("payload_type"))) break;
            type = comptime_type_property(type, next.token);
            p->lex = next;
            v_advance(&p->lex);
        }
        return constant(p, VT_INT, reflected_index(type));
    }
    cf_die(property.line, "V: unsupported typeof property '%.*s'", CF_STR_FMT(name));
}
static VValue parse_dump(VParser *p, int at);
static VValue variable_address(VParser *p, int at);
#include "process_lowering.inc"

static bool branch_hint_name(CfStr name) {
    return cf_str_eq(name, CF_STR_LIT("_likely_")) || cf_str_eq(name, CF_STR_LIT("_unlikely_"));
}

static VValue parse_call(VParser *p, VToken name, uint16_t module) {
    if (module == V_MATH_MODULE) return math_call(p, name);
    bool local = module == current_module(p);
    if (local && cf_str_eq(name.text, CF_STR_LIT("__addr"))) {
        if (!p->unsafe) cf_die(name.line, "V: __addr requires an unsafe block");
        VValue address = variable_address(p, name.line);
        expect(p, ')', "')' after __addr operand");
        address.pointer_identity = true;
        return address;
    }
    if (local && cf_str_eq(name.text, CF_STR_LIT("sizeof"))) {
        VStaticValue size = parse_sizeof(p, name.line);
        return scalar_value(p, size.type, size.value);
    }
    if (local && cf_str_eq(name.text, CF_STR_LIT("isreftype"))) {
        VType type = type_or_expression(p);
        expect(p, ')', "')' after isreftype");
        return is_reference_type(p, type);
    }
    if (local && cf_str_eq(name.text, CF_STR_LIT("typeof"))) return parse_typeof_name(p, name.line);
    if (local && cf_str_eq(name.text, CF_STR_LIT("__offsetof"))) {
        VStaticValue offset = parse_offsetof(p, name.line);
        return scalar_value(p, offset.type, offset.value);
    }
    VType cast = call_cast_type(p, name, module);
    if (cast) return parse_cast(p, name, cast);
    if (local && (cf_str_eq(name.text, CF_STR_LIT("println")) || cf_str_eq(name.text, CF_STR_LIT("print")))) {
        VValue value = display_expression(p);
        expect(p, ')', "')' after print argument");
        return print_value(p, value, name.text.len == 7);
    }
    int id = find_function(p, module, name.text, VT_VOID);
    if (id < 0 && local) {
        int imported = v_find_import(&p->program->files[p->file], name.text, true);
        if (imported == V_MATH_MODULE) return math_call(p, name);
        if (imported >= 0) {
            module = (uint16_t)imported;
            id = find_function(p, module, name.text, VT_VOID);
            local = module == current_module(p);
        }
    }
    if (id < 0) id = specialize_function(p, module, name, VT_VOID, false);
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("dump"))) return parse_dump(p, name.line);
    if (id < 0 && local && branch_hint_name(name.text)) {
        VValue condition = typed_expression(p, 1, VT_BOOL);
        require_type(name.line, VT_BOOL, condition);
        expect(p, ')', "')' after branch hint condition");
        return condition;
    }
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("copy")))
        return copy_array_elements(p, name.line);
    bool string_buffer = module == V_BUILTIN_NAMESPACE && cf_str_eq(name.text, CF_STR_LIT("malloc_string_buffer"));
    if (id < 0 && local && (string_buffer || cf_str_eq(name.text, CF_STR_LIT("malloc_noscan"))))
        return parse_malloc_noscan(p, string_buffer, name.line);
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("vcalloc_heap")))
        return parse_vcalloc_heap(p, name.line);
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("free")))
        return free_raw_bytes(p, name.line, NULL);
    if (id < 0 && local && module == V_BUILTIN_NAMESPACE &&
        cf_str_eq(name.text, CF_STR_LIT("_memory_panic")))
        return allocation_failure(p);
    if (id < 0 && local && (cf_str_eq(name.text, CF_STR_LIT("memdup")) ||
                            cf_str_eq(name.text, CF_STR_LIT("memdup_noscan"))))
        return parse_memdup(p, name);
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("vmemmove")))
        return copy_raw_bytes(p, name, "memmove");
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("vmemcpy")))
        return copy_raw_bytes(p, name, "memcpy");
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("vmemset")))
        return set_raw_bytes(p, name.line);
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("vmemcmp")))
        return compare_raw_bytes(p, name.line);
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("at_exit")))
        return register_exit_callback(p, name.line);
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("tos")))
        return tos_string(p, name.line);
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("utf32_to_str_no_malloc")))
        return encode_utf32_buffer(p, name, true);
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("utf32_decode_to_buffer")))
        return encode_utf32_buffer(p, name, false);
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("arguments"))) {
        expect(p, ')', "')' after arguments");
        return program_arguments(p);
    }
    bool with_code = cf_str_eq(name.text, CF_STR_LIT("error_with_code"));
    if (id < 0 && local && (with_code || cf_str_eq(name.text, CF_STR_LIT("error")))) {
        VValue message = typed_expression(p, 1, VT_STRING);
        require_type(name.line, VT_STRING, message);
        VValue code = constant(p, VT_INT, 0);
        if (with_code) {
            expect(p, ',', "',' before error code");
            code = coerce(p, VT_INT, typed_expression(p, 1, VT_INT), name.line, false);
        }
        expect(p, ')', "')' after error message");
        VValue error = message_error(p, message, code, name.line);
        error.failure = true;
        return error;
    }
    if (id < 0) {
        const VConstant *callback = accessible_constant(p, module, name);
        if (callback && callback->aliased_constant) callback = &constants.data[callback->aliased_constant - 1];
        if (callback && callback_type(callback->type))
            return parse_callback_args(p, constant_value(p, callback), name.line);
    }
    if (id < 0 && local && p->core) {
        const VFunction *caller = &functions[p->core - g_cf.cores];
        if (caller->receiver) {
            VValue receiver = local_value(p, indirect_result(caller->result));
            int method = find_method(p, receiver, name, false);
            if (method >= 0) return parse_function_args(p, method, &receiver);
        }
    }
    if (id < 0 && local) id = register_vlib_function(p, VT_VOID, name);
    if (id < 0 || id == g_cf.main_core_id)
        cf_die(name.line, "V: unknown function '%.*s'", CF_STR_FMT(name.text));
    if (!local && !functions[id].public)
        cf_die(name.line, "V: function '%.*s' is private", CF_STR_FMT(name.text));
    return parse_function_args(p, id, NULL);
}

static VValue foreign_record_address(VParser *p, VType expected, int at) {
    if (kind(p) != '&' || (expected && !c_pointer(expected))) return (VValue){0};
    VLexer after = p->lex;
    v_advance(&after);
    VToken name = after.token;
    if (name.kind != V_NAME) return (VValue){0};
    v_advance(&after);
    if (after.token.kind != ',' && after.token.kind != ')') return (VValue){0};
    int local = find_local(p, name.text);
    VType record = local < 0 ? VT_VOID : underlying(p->locals[local].type);
    if (!record_type(record) || record_of(record)->module != V_C_NAMESPACE) return (VValue){0};
    VType pointer = typed_pointer_tag(record, 1, at);
    if (expected && underlying(expected) != VT_POINTER && underlying(expected) != pointer)
        return (VValue){0};
    p->lex = after;
    VValue argument = local_value(p, local);
    argument.type = expected ? expected : pointer;
    return argument;
}

static bool foreign_byte_pointer(VType type) {
    return underlying(type) == VT_C_STRING || integer_width(underlying(single_pointer_target(type))) == 8;
}

static VValue foreign_argument(VParser *p, VType type, int at) {
    VValue address = foreign_record_address(p, type, at);
    if (address.type) return address;
    VValue arg = call_argument(p, type, false);
    if ((callback_type(type) || type == VT_POINTER) && callback_type(arg.type)) arg = foreign_callback_value(p, arg);
    if (c_pointer(type) && is_int_zero(arg)) arg.type = VT_NIL;
    if (foreign_byte_pointer(type) && foreign_byte_pointer(arg.type)) arg.type = type;
    if (single_pointer_target(type) == VT_INT && single_pointer_target(arg.type) == VT_I32) arg.type = type;
    return coerce(p, type, arg, at, c_integer_conversion(type, arg.type));
}

static VValue foreign_intrinsic(VParser *p, const VForeign *function, const VValue *args) {
    if (function->c_extern || function->variadic || function->noreturn) return (VValue){0};
    if (function->count == 2 && function->result == VT_USIZE &&
        underlying(args[0].type) == VT_USIZE && underlying(args[1].type) == VT_USIZE &&
        cf_str_eq(function->name, CF_STR_LIT("_wymix"))) {
        uint16_t a = args[0].wire, b = args[1].wire;
        uint16_t high = unsigned_product_high(p, a, b);
        return (VValue){.type = VT_USIZE, .wire = op(p, OP_XOR, high, op(p, OP_MUL, a, b))};
    }
    if (function->count != 1 || (function->result != VT_INT && function->result != VT_I32)) return (VValue){0};
    static const struct { CfStr name; uint8_t operation; VType input; } builtins[] = {
        {CF_STR_INIT("__builtin_clz"), OP_CLZ, VT_U32},
        {CF_STR_INIT("__builtin_clzll"), OP_CLZ, VT_USIZE},
        {CF_STR_INIT("__builtin_ctz"), OP_CTZ, VT_U32},
        {CF_STR_INIT("__builtin_ctzll"), OP_CTZ, VT_USIZE},
        {CF_STR_INIT("__builtin_popcount"), OP_POPCNT, VT_U32},
        {CF_STR_INIT("__builtin_popcountll"), OP_POPCNT, VT_USIZE},
    };
    for (size_t i = 0; i < sizeof(builtins) / sizeof(*builtins); i++) {
        if (underlying(args[0].type) != builtins[i].input || !cf_str_eq(function->name, builtins[i].name))
            continue;
        uint16_t count = op(p, builtins[i].operation, args[0].wire, WIRE_NONE);
        if (builtins[i].operation == OP_CLZ && builtins[i].input == VT_U32)
            count = op(p, OP_SUB, count, constant(p, VT_INT, 32).wire);
        return (VValue){.type = function->result, .wire = count};
    }
    return (VValue){0};
}

#include "cbridge_lowering.inc"

static VValue foreign_call(VParser *p, VToken symbol) {
    VForeign *function = resolve_foreign_call(p, symbol);
    if (!function) cf_die(symbol.line, "V: undeclared C function '%.*s'", CF_STR_FMT(symbol.text));
    if (function->constant) cf_die(symbol.line, "V: C constant '%.*s' is not callable", CF_STR_FMT(symbol.text));
    VValue args[MAX_CALL_ARGS];
    for (uint8_t i = 0; i < function->count; i++) {
        if (i) expect(p, ',', "',' between C arguments");
        int at = line(p);
        if (parameter_bit(function->mutable_params, i)) expect(p, V_MUT, "'mut' before C reference argument");
        args[i] = foreign_argument(p, foreign_params.data[function->param_offset + i], at);
    }
    uint8_t count = function->count;
    if (function->variadic && kind(p) != ')') {
        if (count) expect(p, ',', "',' before C variadic arguments");
        do {
            if (count == MAX_CALL_ARGS) cf_die(line(p), "V: too many C arguments");
            int at = line(p);
            VValue value = foreign_record_address(p, VT_VOID, at);
            if (!value.type) value = call_argument(p, VT_POINTER, false);
            value.type = underlying(value.type);
            if (value.type == VT_F32) value = coerce(p, VT_F64, value, at, false);
            else if (value.type == VT_BOOL || narrow_integer(value.type)) value.type = VT_INT;
            if (value.type == VT_NIL) value.type = VT_POINTER;
            if (value.type == VT_VOID || !c_abi_type(value.type))
                cf_die(at, "V: unsupported C variadic argument of type %s", type_name(value.type));
            if (callback_type(value.type)) value = foreign_callback_value(p, value);
            args[count++] = value;
        } while (take(p, ',') && kind(p) != ')');
    }
    expect(p, ')', "')' after C arguments");
    VValue intrinsic = foreign_intrinsic(p, function, args);
    if (intrinsic.type) return intrinsic;
    uint16_t external = bind_header_callbacks(p, function, args, symbol.line);
    VValue value = call(p, OP_EXTERN_CALL, external, function->result, args, count, function->count);
    if (underlying(function->result) == VT_STRING) {
        /* The extern is declared returning char* (see foreign_type):
         * build the V string from its bytes, as for byteptr.vstring().
         * Retype first: as a VT_STRING the value would take string
         * comparison paths instead of pointer handling below. */
        value.type = VT_POINTER;
        uint16_t slot = typed_slot(p, VT_USIZE);
        uint32_t ready = label(p);
        write_slot(p, slot, constant(p, VT_USIZE, 0));
        branch(p, OP_BRZ, value.wire, ready);
        write_slot(p, slot, terminated_buffer_length(p, value));
        mark(p, ready);
        VValue length = read_slot(p, VT_USIZE, slot);
        value = string_from_bytes(p, value, length, false, false, symbol.line);
    }
    if (callback_type(value.type)) value = foreign_callback_value(p, value);
    return function->noreturn ? terminating_call(p, value) : value;
}

static __uint128_t integer_magnitude(VToken tok, VType type, __uint128_t limit) {
    const char *s = tok.text.ptr, *end = s + tok.text.len;
    unsigned base = 10;
    if (end - s >= 2 && s[0] == '0') {
        if (s[1] == 'x' || s[1] == 'X') base = 16;
        if (s[1] == 'o' || s[1] == 'O') base = 8;
        if (s[1] == 'b' || s[1] == 'B') base = 2;
        if (base != 10) s += 2;
    }
    __uint128_t value = 0, cutoff = limit / base;
    unsigned last = (unsigned)(limit % base);
    bool digit = false;
    for (; s < end; s++) {
        if (*s == '_' && digit && s + 1 < end && s[1] != '_') continue;
        unsigned n = *s >= '0' && *s <= '9' ? (unsigned)(*s - '0') :
                     *s >= 'a' && *s <= 'f' ? (unsigned)(*s - 'a' + 10) :
                     *s >= 'A' && *s <= 'F' ? (unsigned)(*s - 'A' + 10) : 16;
        if (n >= base) cf_die(tok.line, "V: invalid integer literal");
        if (value > cutoff || (value == cutoff && n > last))
            cf_die(tok.line, "V: integer literal does not fit %s", type_name(type));
        value = value * base + n;
        digit = true;
    }
    if (!digit) cf_die(tok.line, "V: invalid integer literal");
    return value;
}

static int64_t signed_integer_literal(VToken tok, bool negative, VType type) {
    uint64_t limit = type == VT_USIZE ? UINT64_MAX : unsigned_word(type) ? UINT32_MAX
        : (uint64_t)(integer_width(type) == 64 ? INT64_MAX : INT32_MAX) + negative;
    uint64_t value = (uint64_t)integer_magnitude(tok, type, limit);
    uint64_t bits = negative ? 0 - value : value;
    if (unsigned_word(type)) return (uint32_t)bits;
    int64_t result;
    memcpy(&result, &bits, sizeof(result));
    return result;
}

static VValue runtime_integer_literal(VParser *p, VToken tok, bool negative) {
    VType type = p->expected_integer;
    if (!type || (negative && unsigned_integer(type))) type = VT_INT;
    int64_t value = signed_integer_literal(tok, negative, type);
    if (value >= INT32_MIN && value <= INT32_MAX && (!unsigned_integer(type) || value >= 0))
        type = VT_INT;
    VValue result = constant(p, type, value);
    result.untyped_integer = type == VT_INT;
    result.numeric_literal = true;
    return result;
}

/* Scan only a complete cast operand. Widen its magnitude before applying
 * a unary minus, including when parentheses surround the magnitude. */
static bool take_int128_literal(VParser *p, VType type, __uint128_t *bits) {
    VLexer after = p->lex;
    unsigned groups = 0;
    bool negative = false, sign = false;
    while (after.token.kind == '(' || after.token.kind == '-' || after.token.kind == '+') {
        if (after.token.kind == '(') groups++;
        else {
            if (sign) return false;
            sign = true;
            negative = after.token.kind == '-';
        }
        v_advance(&after);
    }
    if (after.token.kind != V_INTEGER) return false;
    VToken number = after.token;
    v_advance(&after);
    for (unsigned i = 0; i < groups; i++) {
        if (after.token.kind != ')') return false;
        v_advance(&after);
    }
    if (after.token.kind != ')') return false;
    __uint128_t limit = ~(__uint128_t)0;
    if (underlying(type) == VT_I128) limit = (limit >> 1) + negative;
    __uint128_t magnitude = integer_magnitude(number, type, limit);
    *bits = negative ? 0 - magnitude : magnitude;
    p->lex = after;
    return true;
}

static bool take_wide_integer_literal(VParser *p, VType type, int64_t *value) {
    if (!wide_integer(type)) return false;
    VLexer after = p->lex;
    bool negative = after.token.kind == '-';
    if (negative || after.token.kind == '+') v_advance(&after);
    if (after.token.kind != V_INTEGER) return false;
    VToken number = after.token;
    v_advance(&after);
    if (after.token.kind != ')') return false;
    *value = signed_integer_literal(number, negative, type);
    p->lex = after;
    return true;
}

static double float_literal(VToken tok) {
    char text[128];
    if (tok.text.len >= sizeof(text)) cf_die(tok.line, "V: floating-point literal is too long");
    size_t count = 0;
    for (size_t i = 0; i < tok.text.len; i++) {
        char ch = tok.text.ptr[i];
        if (ch == '_') {
            if (!i || i + 1 == tok.text.len || !isdigit((unsigned char)tok.text.ptr[i - 1]) ||
                !isdigit((unsigned char)tok.text.ptr[i + 1]))
                cf_die(tok.line, "V: invalid separator in floating-point literal");
        } else {
            text[count++] = ch;
        }
    }
    text[count] = '\0';
    char *end;
    double value = strtod(text, &end);
    if (end != text + count || !isfinite(value)) cf_die(tok.line, "V: invalid or out-of-range floating-point literal");
    return value;
}

static VValue interpolate_string(VParser *p, VToken text);
static bool parenthesized_index_update(VParser *p, bool lower);

/* T{} for a pointer type builds a distinct chain of pointer slots. The
 * innermost reference owns a default aggregate or is nil for a scalar. */
static VValue generic_pointer_literal(VParser *p, VType type, int at) {
    VType inner = pointer_types.data[underlying(type) - VT_POINTER_BASE].pointee;
    if (pointer_type(inner)) {
        VValue value = generic_pointer_literal(p, inner, at);
        return scalar_reference_copy(p, value, type, at);
    }
    VValue value;
    if (record_type(inner)) {
        value = retain_record_storage(p, default_value(p, inner), at);
    } else if (array_type(inner)) {
        value = transfer_array(p, default_value(p, inner), application_allocations(p, at), V_RECORD_CLONE, true);
    } else return constant(p, type, 0);
    value.type = type;
    return value;
}

/* Positional T{...} follows the specialized type. Keep named array
 * constructor fields on the ordinary len/cap/init path. */
static VValue bound_array_items(VParser *p, VType type, int at) {
    VArrayType array = array_of(type);
    size_t base = array_items.count;
    expect(p, '{', "'{' after array type");
    do {
        int item_line = line(p);
        VValue item = typed_expression(p, 1, array.element);
        collect_array_item(p, item, array.element, item_line);
    } while (take(p, ',') && kind(p) != '}');
    expect(p, '}', "'}' after array elements");
    if (array.length && array_items.count - base != array.length)
        cf_die(at, "V: wrong number of elements for '%s'", type_name(type));
    return finish_array_items(p, type, base);
}

static VValue named_initializer(VParser *p, VType type, int at) {
    if (array_type(type)) return sized_array_literal(p, type);
    if (map_type(type)) return map_literal(p, type);
    if (enum_type(type) || callback_type(type))
        cf_die(at, "V: cannot use a brace initializer for '%s'", type_name(type));
    expect(p, '{', "'{' after initializer type");
    if (record_type(type)) {
        VValue value = record_init(p, record_of(type), '}', at);
        value.type = type;
        return value;
    }
    expect(p, '}', "'}' for an empty initializer");
    return default_value(p, type);
}

static VValue generic_initializer(VParser *p, int generic, VToken name) {
    VType type = specialize_type(p, generic, name, true);
    if (take(p, '(')) return parse_cast(p, name, type);
    return named_initializer(p, type, name.line);
}

static VValue spawn_call(VParser *p, int at, bool detached);
static VValue wait_threads(VParser *p, VValue value);

static void emit_defers(VParser *p, unsigned first);
#include "shared_lowering.inc"
#include "template_lowering.inc"

static bool comptime_string_token(int k) {
    return k == V_CT_MOD || k == V_CT_OS || k == V_CT_CC || k == V_CT_BACKEND || k == V_CT_FN;
}

static CfStr comptime_string(VParser *p, VToken tok) {
    switch (tok.kind) {
    case V_CT_MOD: {
        CfStr module = p->program->modules[current_module(p)].name;
        return module.len ? module : CF_STR_LIT("main");
    }
    case V_CT_OS: return cf_str_cstr(v_target_platform());
    case V_CT_CC: return CF_STR_LIT(V_HOST_CC);
    case V_CT_BACKEND: return CF_STR_LIT("native");
    case V_CT_FN:
        if (p->core && !p->in_constant) return functions[p->core - g_cf.cores].name;
        return CF_STR_LIT("");
    default: cf_die(tok.line, "V: expected a compile-time string");
    }
}

static bool assignment_path(VLexer *lex);
static VValue assignment_with_value(VParser *p, VAssignment context, VValue supplied);

static VValue operand(VParser *p) {
    if (kind(p) == V_NAME) {
        VLexer path = p->lex;
        v_advance(&path);
        if (assignment_path(&path) && (path.token.kind == V_INC || path.token.kind == V_DEC)) {
            /* Use the assignment's original load so subscripts run only once. */
            VValue before = assignment_with_value(p, V_ASSIGN_STATEMENT, (VValue){0});
            if (!before.type) cf_die(path.token.line, "V: unsupported postfix expression target");
            if (kind(p) == ')' || kind(p) == ']')
                v_warning(p, path.token.line, "`%.*s` operator can only be used as a statement",
                          CF_STR_FMT(path.token.text));
            return before;
        }
    }
    if (lock_start(p)) {
        VJoin join = {.slot = WIRE_NONE, .expected = expected_expression_type(p)};
        if (lock_block(p, &join)) return (VValue){.wire = WIRE_NONE, .terminates = true};
        return join_value(p, join);
    }
    VToken tok = token(p);
    if (tok.kind == V_CT_TYPEOF || (tok.kind == V_NAME && peek(p) == '[' &&
        (cf_str_eq(tok.text, CF_STR_LIT("typeof")) || cf_str_eq(tok.text, CF_STR_LIT("sizeof")) ||
         cf_str_eq(tok.text, CF_STR_LIT("isreftype"))))) {
        v_advance(&p->lex);
        if (take(p, '(')) return parse_typeof_name(p, tok.line);
        if (cf_str_eq(tok.text, CF_STR_LIT("typeof")) && kind(p) == '[') {
            VLexer probe = p->lex;
            v_advance(&probe);
            VToken name = probe.token;
            if (name.kind == V_NAME && find_generic_record(current_module(p), name.text) >= 0) {
                v_advance(&probe);
                if (probe.token.kind == ']') {
                    v_advance(&probe);
                    if (v_skip_group(&probe, '(') && probe.token.kind == '.') {
                        v_advance(&probe);
                        if (cf_str_eq(probe.token.text, CF_STR_LIT("name"))) {
                            p->lex = probe;
                            v_advance(&p->lex);
                            return literal(p, v_store_string_text(name.text, name.line));
                        }
                    }
                }
            }
        }
        VType type = reflected_type_argument(p);
        if (cf_str_eq(tok.text, CF_STR_LIT("sizeof"))) return constant(p, VT_U32, v_type_size(p, type, tok.line));
        if (cf_str_eq(tok.text, CF_STR_LIT("isreftype"))) return is_reference_type(p, type);
        if (!take(p, '.')) return type_name_value(p, type, tok.line);
        return reflected_property(p, type, expect(p, V_NAME, "a typeof property"));
    }
    if (kind(p) == V_STRUCT || kind(p) == V_UNION) {
        VLexer after = p->lex;
        v_advance(&after);
        if (after.token.kind == '{' && v_skip_group(&after, '{') && after.token.kind == '{') {
            VType type = comptime_anonymous_struct(p, tok.line);
            for (unsigned i = 0; i < record_of(type)->field_count; i++) record_of(type)->fields[i].mutable = true;
            expect(p, '{', "'{' after anonymous type");
            return record_init(p, record_of(type), '}', tok.line);
        }
        v_advance(&p->lex);
        VType expected = expected_expression_type(p);
        return anonymous_literal(p, tok, expected);
    }
    if (take(p, V_CT_TEMPLATE) || take(p, V_CT_HTML) || take(p, V_CT_EMBED)) return file_directive(p, tok);
    if (take(p, V_SPAWN)) return spawn_call(p, tok.line, false);
    if (tok.kind == '?') {
        VType type = parse_type(p);
        VType item = record_of(type)->fields[0].type;
        if (kind(p) == '{') {
            if (peek(p) == '}') {
                if (comptime_struct_type(item))
                    check_literal_fields(p, record_of(item), SIZE_MAX, tok.line);
                v_advance(&p->lex);
                v_advance(&p->lex);
                return default_value(p, type);
            }
            if (array_type(item)) return pack_option(p, type, sized_array_literal(p, item), tok.line);
            if (!record_type(item) || map_type(item) || option_type(item))
                cf_die(tok.line, "V: nonempty option literals require an array or struct initializer");
            v_advance(&p->lex);
            VValue payload = record_init(p, record_of(item), '}', tok.line);
            payload.type = item;
            return pack_option(p, type, payload, tok.line);
        }
        expect(p, '(', "'(' after option type");
        VValue payload = typed_expression(p, 1, item);
        expect(p, ')', "')' after option value");
        if (payload.type == VT_BOOL && integer_width(item)) payload = coerce(p, item, payload, tok.line, true);
        if (item == VT_BOOL && integer_width(payload.type))
            payload = compare(p, CC_NE, payload, constant(p, payload.type, 0));
        if (payload.type != item && underlying(payload.type) == underlying(item))
            payload = coerce(p, item, payload, tok.line, true);
        return coerce(p, type, payload, tok.line, false);
    }
    if (tok.kind == V_NAME && cf_str_eq(tok.text, CF_STR_LIT("map")) &&
        peek(p) == '[' && find_local(p, tok.text) < 0) {
        VType type = parse_type(p);
        return map_literal(p, type);
    }
    if (kind(p) == V_CHAN) {
        VType type = parse_type(p);
        expect(p, '{', "'{' after channel type");
        VValue capacity;
        if (take(p, '}')) {
            capacity = constant(p, VT_INT, 0);
        } else {
            VToken field = expect(p, V_NAME, "cap in channel constructor");
            if (!cf_str_eq(field.text, CF_STR_LIT("cap"))) cf_die(field.line, "V: expected cap in channel constructor");
            expect(p, ':', "':' after channel cap");
            capacity = expression(p, 1);
            take(p, ',');
            expect(p, '}', "'}' after channel capacity");
        }
        return new_channel(p, type, capacity, tok.line);
    }
    if (take(p, V_FN)) return parse_function_literal(p, tok.line, VT_VOID);
    if (take(p, '.')) {
        if (!p->expected_enum) cf_die(tok.line, "V: shorthand enum member needs a known enum type");
        VToken member = expect_member_name(p, "an enum member");
        return constant(p, p->expected_enum, find_enum_member(p->expected_enum, member));
    }
    if (kind(p) == '(') {
        VType expected = expected_expression_type(p);
        if (variant_destination(expected)) {
            VLexer after = p->lex;
            if (v_skip_group(&after, '(') && !ends_expression(after.token.kind)) expected = VT_VOID;
        }
        v_advance(&p->lex);
        VValue value = expected ? typed_expression(p, 1, expected) : expression(p, 1);
        expect(p, ')', "')'");
        return value;
    }
    if (kind(p) == '[') return array_literal(p, VT_VOID);
    if (kind(p) == '{') return map_literal(p, VT_VOID);
    if (take(p, V_INTEGER)) return runtime_integer_literal(p, tok, false);
    if (take(p, V_RUNE)) return constant(p, VT_RUNE, v_rune_value(tok));
    if (take(p, V_FLOAT)) {
        VValue value = untyped_float_constant(p, float_literal(tok));
        value.numeric_literal = true;
        return value;
    }
    if (take(p, V_STRING)) return v_string_literal(p, store_v_literal(tok));
    if (take(p, V_RAWSTRING)) return literal(p, v_store_string(tok));
    if (take(p, V_INTERPOLATED_STRING)) return interpolate_string(p, tok);
    if (take(p, V_CT_FILE) || take(p, V_CT_DIR) || take(p, V_CT_LINE))
        return literal(p, v_location_literal(&p->program->files[p->file], tok));
    if (comptime_string_token(tok.kind)) {
        v_advance(&p->lex);
        return literal(p, v_store_string_text(comptime_string(p, tok), tok.line));
    }
    if (take(p, V_CT_VMOD_FILE)) return literal(p, v_manifest_literal(p->program, p->file, tok.line));
    if (take(p, V_CT_VMODROOT)) return literal(p, vmodroot_literal(p));
    if (take(p, V_CT_VEXEROOT)) return literal(p, vexeroot_literal(p, tok.line));
    if (take(p, V_CT_VEXE)) return literal(p, vexe_literal(p, tok.line));
    if (take(p, V_CT_METHOD) || take(p, V_CT_OWNER) ||
        take(p, V_CT_LOCATION) || take(p, V_CT_FILE_LINE)) {
        const VFunction *function = p->core && !p->in_constant ? &functions[p->core - g_cf.cores] : NULL;
        CfStr name = function && function->name.len ? function->name : CF_STR_LIT("");
        if (tok.kind == V_CT_OWNER) {
            if (function && function->owner.len) return literal(p, v_store_string_text(function->owner, tok.line));
            return string_constant(p, function && function->receiver ? type_name(function->receiver) : "");
        }
        if (tok.kind == V_CT_LOCATION || tok.kind == V_CT_FILE_LINE) {
            VToken file = tok;
            file.kind = V_CT_FILE;
            uint32_t offset = v_location_literal(&p->program->files[p->file], file);
            const char *path = g_cf.str_pool + offset;
            const char *slash = strrchr(path, '/');
            CfStr module = p->program->modules[current_module(p)].name;
            if (!module.len) module = CF_STR_LIT("main");
            char text[PATH_MAX + 2 * CF_IDENT_SIZE + 32];
            if (tok.kind == V_CT_FILE_LINE)
                snprintf(text, sizeof(text), "%s:%d", slash ? slash + 1 : path, tok.line);
            else snprintf(text, sizeof(text), "%s:%d, %.*s.%.*s", path, tok.line, CF_STR_FMT(module), CF_STR_FMT(name));
            return string_constant(p, text);
        }
        if (tok.kind == V_CT_METHOD && function && (function->owner.len || function->receiver)) {
            CfStr owner = function->owner.len ? function->owner : cf_str_cstr(type_name(function->receiver));
            uint32_t offset = cf_reserve_literal(owner.len + name.len + 2);
            char *qualified = g_cf.str_pool + offset;
            memcpy(qualified, owner.ptr, owner.len);
            qualified[owner.len] = '.';
            cf_str_terminate(qualified + owner.len + 1, name);
            return literal(p, offset);
        }
        return literal(p, v_store_string_text(name, tok.line));
    }
    if (kind(p) == '$' && cf_str_eq(tok.text, CF_STR_LIT("$res"))) {
        if (!p->in_defer || !p->result_type || result_type(p->result_type))
            cf_die(tok.line, "V: $res requires a value return in defer");
        v_advance(&p->lex);
        expect(p, '(', "'(' after $res");
        bool tuple = tuple_type(p->result_type);
        int64_t index = 0;
        if (tuple) index = signed_integer_literal(expect(p, V_INTEGER, "a return index"), false, VT_INT);
        expect(p, ')', "')' after $res");
        if (!record_type(p->result_type) && p->return_slot == WIRE_NONE)
            cf_die(tok.line, "V: no saved return value for $res");
        VValue result = read_slot(p, p->result_type, record_type(p->result_type) ? 0 : p->return_slot);
        if (!tuple) return result;
        const VRecord *record = record_of(result.type);
        if (index < 0 || index >= record->field_count) cf_die(tok.line, "V: $res index out of bounds");
        return load_field(p, result, &record->fields[index]);
    }
    if (kind(p) == V_CT_EVAL || (kind(p) == '$' && tok.text.len > 1)) {
        VStaticValue value = parse_comptime_value(p);
        if (!integer_width(value.type) && !floating(value.type) && value.type != VT_STRING && value.type != VT_BOOL)
            cf_die(tok.line, "V: expected a scalar compile-time result");
        return scalar_value(p, value.type, value.value);
    }
    if (take(p, V_CT_ZERO) || take(p, V_CT_NEW))
        return comptime_default(p, tok.kind == V_CT_NEW, tok.line);
    if (take(p, V_CT_DEFINE)) {
        bool saving = p->saving_static;
        p->saving_static = true;
        VStaticValue value = parse_define_value(p, tok.line);
        p->saving_static = saving;
        return scalar_value(p, value.type, value.value);
    }
    if (take(p, V_CSTRING)) {
        tok.text = cf_str(tok.text.ptr + 1, tok.text.len - 1);
        uint32_t offset = v_store_string(tok);
        VValue value = literal(p, offset);
        value.single_c_byte = g_cf.str_used == offset + 2;
        if (!p->lex.newline_before && kind(p) == '(' && peek(p) == ')') {
            v_advance(&p->lex);
            v_advance(&p->lex);
            return value;
        }
        value.type = VT_C_STRING;
        return value;
    }
    if (take(p, V_TRUE) || take(p, V_FALSE)) return constant(p, VT_BOOL, tok.kind == V_TRUE);
    if (take(p, V_IF) || take(p, V_MATCH) || take(p, V_CT_IF) || take(p, V_CT_MATCH) || take(p, V_UNSAFE)) {
        VType expected = expected_expression_type(p);
        VJoin join = {.slot = WIRE_NONE, .expected = expected,
                      .returns_result = p->result_return_depth == p->depth && result_type(p->result_type)};
        bool terminates;
        if (tok.kind == V_IF) {
            join.infer_branch_integer = true;
            terminates = if_control(p, &join);
        }
        else if (tok.kind == V_MATCH) terminates = match_control(p, &join);
        else if (tok.kind == V_CT_IF) terminates = comptime_control(p, &join, false);
        else if (tok.kind == V_CT_MATCH) terminates = comptime_match(p, &join, false);
        else {
            bool old_unsafe = p->unsafe;
            p->unsafe = true;
            terminates = block(p, &join);
            p->unsafe = old_unsafe;
        }
        if (terminates) return (VValue){.type = VT_VOID, .wire = WIRE_NONE, .terminates = true};
        return join_value(p, join);
    }
    if (take(p, V_NAME)) {
        if (cf_str_eq(tok.text, CF_STR_LIT("none"))) return (VValue){.type = VT_NONE, .wire = WIRE_NONE};
        if (cf_str_eq(tok.text, CF_STR_LIT("nil"))) {
            if (!p->unsafe) cf_die(tok.line, "V: nil requires unsafe");
            return constant(p, VT_NIL, 0);
        }
        if (cf_str_eq(tok.text, CF_STR_LIT("C")) && take(p, '.')) {
            VToken symbol = expect(p, V_NAME, "a C symbol name");
            const VGlobal *cglobal = find_global(current_module(p), symbol.text);
            if (cglobal && cglobal->c_extern) return global_value(p, cglobal);
            VType type = kind(p) == '{' ? declared_c_record_type(p, symbol) : VT_VOID;
            if (type) {
                expect(p, '{', "'{' after C struct type");
                VRecord *record = record_of(type);
                if (!record->opaque_c) return record_init(p, record, '}', symbol.line);
                expect(p, '}', "'}' for an opaque C initializer");
                return default_value(p, type);
            }
            if (take(p, '(')) {
                VType alias = c_alias_type(p, symbol);
                return alias ? parse_cast(p, symbol, alias) : foreign_call(p, symbol);
            }
            const VForeign *declaration = find_foreign(symbol.text);
            if (!declaration) declaration = register_libc_variable(p, symbol);
            if (declaration && declaration->address) {
                VValue address = foreign_variable_address(p, declaration);
                return load_field(p, address, &(VField){.type = declaration->result});
            }
            if (declaration && declaration->constant)
                return call(p, OP_EXTERN_CALL, declaration->id, declaration->result, NULL, 0, 0);
            if (declaration) {
                if (declaration->variadic || declaration->noreturn)
                    cf_die(symbol.line, "V: cannot take this C function as a callback");
                const VType *params = declaration->count ? foreign_params.data + declaration->param_offset : NULL;
                VType callback = callback_tag(declaration->result, params, declaration->count,
                                              (VParameterMask){0}, false, symbol.line);
                uint16_t address = emit(p, OP_CORE_ADDR, FLAG_PURE, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, declaration->id);
                return (VValue){.type = callback, .wire = address};
            }
            if (cf_str_eq(symbol.text, CF_STR_LIT("NULL"))) return constant(p, VT_NIL, 0);
            VStaticValue value = c_numeric_constant(p, symbol);
            return scalar_value(p, value.type, value.value);
        }
        int index = find_local(p, tok.text);
        if (index < 0 && kind(p) != '.' && kind(p) != '(' && kind(p) != '{') {
            VValue variant = comptime_variant_value(p, tok);
            if (variant.type) return variant;
            VValue metadata = comptime_field_value(p, tok);
            if (metadata.type) return metadata;
        }
        if (index < 0 && kind(p) == '.') {
            VValue field = comptime_field_value(p, tok);
            if (field.type) return field;
            VType bound = bound_type(p, tok.text);
            if (bound) {
                v_advance(&p->lex);
                VToken method = reflected_method_selector(p, token(p));
                if (method.kind) {
                    v_advance(&p->lex);
                    int id = find_method(p, (VValue){.type = bound}, method, true);
                    return function_reference(p, id, method);
                }
                if ((alias_type(bound) || enum_type(bound) || record_type(bound)) && peek(p) == '(') {
                    uint16_t module = alias_type(bound) ? alias_of(bound)->module : record_of(bound)->module;
                    VToken owner = {.kind = V_NAME, .line = tok.line, .text = cf_str_cstr(type_name(bound))};
                    return parse_type_member(p, module, owner);
                }
                VToken property = expect(p, V_NAME, "a compile-time type property");
                return reflected_property(p, bound, property);
            }
        }
        if (kind(p) == '(' && (line(p) == tok.line || !parenthesized_index_update(p, false))) {
            v_advance(&p->lex);
            if (index >= 0) return parse_callback_args(p, local_value(p, index), tok.line);
            const VGlobal *global = visible_global(p, tok.text);
            if (global && callback_type(global->type)) return parse_callback_args(p, global_value(p, global), tok.line);
            return parse_call(p, tok, current_module(p));
        }
        if (index < 0 && kind(p) == '{') {
            if (cf_str_eq(tok.text, CF_STR_LIT("string"))) return raw_string_literal(p, tok.line);
            VType type = bound_type(p, tok.text);
            if (type && !comptime_struct_type(type) && peek(p) == '}') {
                v_advance(&p->lex);
                v_advance(&p->lex);
                if (pointer_type(type)) return generic_pointer_literal(p, type, tok.line);
                return default_value(p, type);
            }
            if (type && array_type(type)) {
                VLexer first = p->lex;
                v_advance(&first);
                v_advance(&first);
                if (first.token.kind != ':')
                    return bound_array_items(p, type, tok.line);
            }
            if (type && (integer_width(type) || floating(type) || type == VT_BOOL)) {
                v_advance(&p->lex);
                VValue item = typed_expression(p, 1, type);
                expect(p, '}', "'}' after scalar initializer");
                if (type == VT_BOOL && integer_width(item.type))
                    return compare(p, CC_NE, item, constant(p, item.type, 0));
                return coerce(p, type, item, tok.line, true);
            }
            if (!type) type = named_type(p, current_module(p), tok);
            if (type) return named_initializer(p, type, tok.line);
            int generic = unqualified_generic_record(p, tok.text);
            if (generic >= 0) return generic_initializer(p, generic, tok);
        }
        if (index < 0 && kind(p) == '[') {
            int generic = unqualified_generic_record(p, tok.text);
            if (generic >= 0) return generic_initializer(p, generic, tok);
            int id = specialize_function(p, current_module(p), tok, VT_VOID, true);
            int imported = v_find_import(&p->program->files[p->file], tok.text, true);
            if (id < 0 && imported >= 0)
                id = specialize_function(p, (uint16_t)imported, tok, VT_VOID, true);
            if (id >= 0) {
                if (!take(p, '(')) return function_reference(p, id, tok);
                return parse_function_args(p, id, NULL);
            }
        }
        if (index < 0 && kind(p) == '.') {
            const VConstant *qualified = current_module_constant(p, tok.text, &p->lex);
            if (qualified) return constant_value(p, qualified);
            int owner_module = type_member_module(p, tok.text);
            if (owner_module >= 0) {
                v_advance(&p->lex);
                return parse_type_member(p, (uint16_t)owner_module, tok);
            }
            int module = v_find_import(&p->program->files[p->file], tok.text, false);
            if (module < 0 && cf_str_eq(tok.text, p->program->modules[current_module(p)].name) &&
                !find_global(current_module(p), tok.text) && !find_constant(current_module(p), tok.text))
                module = current_module(p);
            if (module >= 0) {
                v_advance(&p->lex);
                VToken member = expect(p, V_NAME, "a module member");
                if (kind(p) == '.') {
                    const VConstant *value = accessible_constant(p, module, member);
                    if (value) return constant_value(p, value);
                    v_advance(&p->lex);
                    return parse_type_member(p, (uint16_t)module, member);
                }
                VType type = kind(p) == '{' ? named_type(p, (uint16_t)module, member) : VT_VOID;
                if (type) return named_initializer(p, type, member.line);
                if (kind(p) == '[' || kind(p) == '{') {
                    int generic = find_generic_record((uint16_t)module, member.text);
                    if (generic >= 0) return generic_initializer(p, generic, member);
                    int id = kind(p) == '[' ? specialize_function(p, (uint16_t)module, member, VT_VOID, true) : -1;
                    if (id >= 0) {
                        if (!take(p, '(')) return function_reference(p, id, member);
                        return parse_function_args(p, id, NULL);
                    }
                }
                if (take(p, '(')) {
                    if (module == current_module(p)) {
                        int id = find_function(p, module, member.text, VT_VOID);
                        if (id >= 0) return parse_function_args(p, id, NULL);
                    }
                    return parse_call(p, member, (uint16_t)module);
                }
                const VConstant *value = accessible_constant(p, module, member);
                if (value) return constant_value(p, value);
                int id = find_function(p, (uint16_t)module, member.text, VT_VOID);
                if (id < 0 && callback_type(expected_expression_type(p)))
                    id = specialize_qualified_function(p, module, member, VT_VOID, (CfStr){0}, false, expected_expression_type(p));
                if (id >= 0) return function_reference(p, id, member);
                cf_die(member.line, "V: unknown module member '%.*s'", CF_STR_FMT(member.text));
            }
        }
        if (index < 0) {
            const VGlobal *global = visible_global(p, tok.text);
            if (global) return global_value(p, global);
            int imported = v_find_import(&p->program->files[p->file], tok.text, true);
            const VConstant *value = unqualified_constant(p, tok, imported);
            if (value) return constant_value(p, value);
            int id = find_function(p, current_module(p), tok.text, VT_VOID);
            if (id < 0 && imported >= 0) id = find_function(p, (uint16_t)imported, tok.text, VT_VOID);
            if (id < 0 && imported < 0) id = register_vlib_function(p, VT_VOID, tok);
            if (id < 0 && callback_type(expected_expression_type(p)))
                id = specialize_qualified_function(p, imported < 0 ? current_module(p) : imported, tok, VT_VOID,
                                                   (CfStr){0}, false, expected_expression_type(p));
            if (id >= 0) return function_reference(p, id, tok);
            cf_die(tok.line, "V: unknown variable '%.*s'", CF_STR_FMT(tok.text));
        }
        if (p->locals[index].aggregate_slot && (kind(p) == V_IS || kind(p) == V_NOT_IS || kind(p) == V_AS))
            index = p->locals[index].aggregate_slot - 1;
        return local_value(p, index);
    }
    cf_die(tok.line, "V: expected expression");
}

static VValue collection_length(VParser *p, VValue value, int at) {
    if (map_type(value.type)) value = load_field(p, value, &record_of(value.type)->fields[0]);
    if (array_type(value.type)) return array_length(p, value);
    if (underlying(value.type) == VT_STRING) {
        uint16_t result = WIRE_NONE;
        uint32_t done = 0;
        if (value.string_size) {
            VValue size = {.type = VT_INT, .wire = value.string_size - 1};
            if (g_cf.nodes[value.wire].op == OP_STR_ADDR && g_cf.nodes[size.wire].op == OP_CONST)
                return size;
            VValue pointer = {.type = VT_POINTER, .wire = value.wire};
            VValue empty = {.type = VT_POINTER, .wire = string_constant(p, "").wire};
            uint16_t cleared = compare(p, CC_EQ, pointer, empty).wire;
            size.wire = emit(p, OP_MUX, FLAG_PURE, 0, constant(p, VT_INT, 0).wire, size.wire, cleared, 0);
            result = typed_slot(p, VT_INT);
            done = label(p);
            write_slot(p, result, size);
            branch(p, OP_BRNZ, compare(p, CC_GE, size, constant(p, VT_INT, 0)).wire, done);
        }
        VValue size = native_call(p, "strlen", TY_U64, &value, 1, 1);
        VValue length = {.type = VT_INT, .wire = op(p, OP_SXTW, size.wire, WIRE_NONE)};
        if (result == WIRE_NONE) return length;
        write_slot(p, result, length);
        mark(p, done);
        return read_slot(p, VT_INT, result);
    }
    cf_die(at, "V: expected an array or a string");
}

static void guard_or_panic(VParser *p, uint16_t valid, const char *message) {
    if (p->share_panics) {
        for (unsigned i = 0; i < p->panic_count; i++) {
            if (strcmp(message, g_cf.str_pool + p->panic_blocks[i].message)) continue;
            branch(p, OP_BRZ, valid, p->panic_blocks[i].target);
            return;
        }
        if (p->panic_count < sizeof(p->panic_blocks) / sizeof(*p->panic_blocks)) {
            unsigned i = p->panic_count++;
            p->panic_blocks[i].message = cf_store_literal(message, strlen(message) + 1);
            p->panic_blocks[i].target = label(p);
            branch(p, OP_BRZ, valid, p->panic_blocks[i].target);
            return;
        }
    }
    uint32_t ok = label(p);
    branch(p, OP_BRNZ, valid, ok);
    failure_exit(p, "V panic: ", string_constant(p, message));
    emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    mark(p, ok);
}

static uint32_t sum_type_index(VType type, VType target, CfStr spelling, int at) {
    const VRecord *sum = record_of(type);
    int index = sum_variant_index(sum, target, spelling);
    if (index < 0) cf_die(at, "V: '%s' is not a variant of '%s'", type_name(target), sum->name);
    return (uint32_t)index;
}

static VValue variant_receiver(VParser *p, VValue value) {
    value = narrow_option_member(p, value);
    VType target = single_pointer_target(value.type);
    if (interface_type(target) || sum_type(target)) {
        guard_or_panic(p, value.wire, "cannot inspect a nil variant reference");
        value.type = target;
    }
    return value;
}

/* A null output requests only the type test. The helper is emitted after
 * function bodies, when the concrete types boxed by callers are known. */
static VValue dynamic_interface_check(VParser *p, VValue source, VType target, VValue *out, int at) {
    VRecordOperation operation = underlying(source.type) == VT_ERROR ? V_ERROR_CAST : V_INTERFACE_CAST;
    uint16_t id = record_helper(target, operation, at);
    VValue args[] = {out ? *out : constant(p, VT_POINTER, 0), source};
    return call(p, OP_CORE_CALL, id, VT_BOOL, args, 2, 2);
}

static VValue dynamic_interface_cast(VParser *p, VValue source, VType target, int at) {
    VType view = method_receiver_type(target);
    VValue result = new_record(p, view);
    VValue matches = dynamic_interface_check(p, source, view, &result, at);
    guard_or_panic(p, matches.wire, "interface cast failed");
    if (view != target) {
        result = retain_record_storage(p, result, at);
        result.type = target;
    }
    result.writable = source.writable;
    result.interface_box = result.wire + 1;
    return result;
}

static VValue variant_test(VParser *p, VValue value, VType target, CfStr spelling, VToken op) {
    VValue tag;
    VType expected = interface_tag(target);
    if (interface_type(target) && (interface_type(value.type) || underlying(value.type) == VT_ERROR)) {
        VValue matches = dynamic_interface_check(p, value, target, NULL, op.line);
        if (op.kind == V_NOT_IS) return compare(p, CC_EQ, matches, constant(p, VT_BOOL, 0));
        return matches;
    }
    if (underlying(value.type) == VT_ERROR) {
        if (!record_type(expected) && !scalar_error_type(expected))
            cf_die(op.line, "V: IError type tests require an error type");
        if (expected == VT_MESSAGE_ERROR) expected = VT_ERROR;
        tag = error_tag(p, value);
    } else {
        if (sum_type(value.type)) expected = sum_type_index(value.type, target, spelling, op.line);
        else if (!interface_type(value.type))
            cf_die(op.line, "V: '%.*s' requires an interface or sum type", CF_STR_FMT(op.text));
        else expected = interface_identity(expected, op.line);
        tag = interface_type(value.type) ? interface_match_tag(p, value) : load_field(p, value, &sum_tag_field);
    }
    return compare(p, op.kind == V_NOT_IS ? CC_NE : CC_EQ, tag, constant(p, VT_INT, expected));
}

static VValue interface_payload(VParser *p, VValue value, VType target, int at) {
    if (underlying(value.type) == VT_ERROR && target == VT_MESSAGE_ERROR) {
        VValue result = new_record(p, target);
        store_field(p, result, &record_of(target)->fields[0], error_value(p, value, true));
        store_field(p, result, &record_of(target)->fields[1], error_value(p, value, false));
        return result;
    }
    VField field = {.type = record_type(target) ? typed_pointer_tag(target, 1, at) : target, .offset = 8};
    VValue cast = load_field(p, value, &field);
    if (underlying(value.type) == VT_ERROR && !scalar_error_type(target)) cast = error_inline_data(p, value, cast);
    cast.type = target;
    if (interface_type(value.type) && record_type(method_receiver_type(target)))
        cast.interface_box = value.wire + 1;
    return cast;
}

static VValue narrowed_record_storage(VParser *p, VValue value, int at) {
    VType receiver = method_receiver_type(value.type);
    if (!sum_type(receiver) && !interface_type(receiver)) return value;
    VValue payload = narrow_variant_value(p, value, at);
    if (payload.type == value.type || !record_type(method_receiver_type(payload.type))) return value;
    payload.addressable_record = value.addressable_record;
    payload.stable_record = value.stable_record;
    payload.writable = value.writable;
    return payload;
}

/* A selector cast reads the field's payload, using its default for none.
 * Never read absent storage, which may contain an uninitialized string. */
static VValue option_field_for_cast(VParser *p, VValue option) {
    VType type = record_of(option.type)->fields[0].type;
    VJoin join = {.slot = WIRE_NONE};
    uint32_t missing = label(p), done = label(p);
    branch(p, OP_BRZ, load_field(p, option, &sum_tag_field).wire, missing);
    store_join_value(p, &join, load_option_payload(p, option), line(p));
    jump(p, done);
    mark(p, missing);
    store_join_value(p, &join, default_value(p, type), line(p));
    mark(p, done);
    return join_value(p, join);
}

static VValue variant_cast(VParser *p, VValue value, VToken cast, bool selector) {
    CfStr spelling = token(p).text;
    VType target = parse_type(p);
    if (value.type == target) return value;
    if (option_type(value.type) && !void_option(value.type)) {
        if (sum_type(record_of(value.type)->fields[0].type)) {
            guard_or_panic(p, load_field(p, value, &sum_tag_field).wire, "option not set");
            value = load_option_payload(p, value);
        } else if (selector) {
            value = option_field_for_cast(p, value);
        }
    }
    value = variant_receiver(p, value);
    if (value.type == target) return value;
    if (interface_type(method_receiver_type(target)) && (interface_type(value.type) || underlying(value.type) == VT_ERROR))
        return dynamic_interface_cast(p, value, target, cast.line);
    VValue matches = variant_test(p, value, target, spelling, cast);
    if (sum_type(value.type)) {
        /* is and match distinguish explicitly declared aliases. An as cast
         * may read the same payload through another alias of its type. */
        const VRecord *sum = record_of(value.type);
        uint32_t index = sum_type_index(value.type, target, spelling, cast.line);
        for (uint32_t i = 0; i < sum->field_count; i++) {
            VType other = sum->fields[i].type;
            if (i == index || other == target || (!alias_type(other) && !alias_type(target)) ||
                underlying(other) != underlying(target) || enum_identity(other) != enum_identity(target)) continue;
            VValue tag = load_field(p, value, &sum_tag_field);
            VValue alias = compare(p, CC_EQ, tag, constant(p, VT_INT, i));
            matches.wire = op(p, OP_OR, matches.wire, alias.wire);
        }
        guard_or_panic(p, matches.wire, "sum type cast failed");
        VValue payload = load_field(p, value, &sum->fields[index]);
        payload.type = target;
        if (record_type(target)) payload.stable_record = value.stable_record || value.reference_result;
        return payload;
    }
    guard_or_panic(p, matches.wire, "interface cast failed");
    return interface_payload(p, value, target, cast.line);
}

#include "byte_lowering.inc"
#include "string_lowering.inc"
#include "interpolation_lowering.inc"

static VValue vbytes(VParser *p, VValue pointer, int at) {
    if (!p->unsafe) cf_die(at, "V: vbytes requires unsafe");
    VValue length = coerce(p, VT_INT, typed_expression(p, 1, VT_INT), at, false);
    expect(p, ')', "')' after vbytes length");
    VValue zero = constant(p, VT_INT, 0), nil = constant(p, VT_POINTER, 0);
    guard_or_panic(p, compare(p, CC_GE, length, zero).wire, "negative vbytes length");
    VValue empty = compare(p, CC_EQ, length, zero), present = compare(p, CC_NE, pointer, nil);
    guard_or_panic(p, op(p, OP_OR, empty.wire, present.wire), "nil vbytes buffer");
    VValue size = {.type = VT_USIZE, .wire = length.wire};
    if (pointer.buffer_capacity) {
        VValue capacity = {.type = VT_USIZE, .wire = pointer.buffer_capacity - 1};
        guard_or_panic(p, compare(p, CC_LE, size, capacity).wire, "vbytes length exceeds buffer size");
    }
    if (pointer.buffer_storage) {
        uint32_t done = label(p);
        VValue storage = {.type = VT_POINTER, .wire = pointer.buffer_storage - 1};
        branch(p, OP_BRZ, storage.wire, done);
        VValue base = load_field(p, storage, &raw_buffer_address);
        branch(p, OP_BRNZ, compare(p, CC_NE, base, pointer).wire, done);
        VValue capacity = load_field(p, storage, &raw_buffer_capacity);
        guard_or_panic(p, compare(p, CC_LE, size, capacity).wire, "vbytes length exceeds buffer size");
        mark(p, done);
    }
    VType type = array_tag(VT_BYTE, 0, at);
    VValue view = stack_value(p, type, reserve_stack(p, V_ARRAY_HEADER, 8));
    init_array(p, view, pointer.wire, length);
    store_field(p, view, &array_slice_marker, nil);
    store_field(p, view, &array_external_data, constant(p, VT_BOOL, 1));
    return view;
}

/* Collection lengths are signed 32-bit values. Saturating before relative
 * indexing keeps oversized bounds out of range instead of wrapping them. */
static VValue collection_bound(VParser *p, VValue bound, int at) {
    bound.type = underlying(bound.type);
    if (!integer_width(bound.type)) cf_die(at, "V: a slice bound must be an integer");
    if (bound.type == VT_INT) return bound;
    VValue high = constant(p, VT_INT, INT32_MAX);
    VValue above = compare_integers(p, CC_GT, bound, high);
    bound.wire = emit(p, OP_MUX, FLAG_PURE, 0, high.wire, bound.wire, above.wire, 0);
    if (!unsigned_integer(bound.type)) {
        VValue low = constant(p, VT_INT, INT32_MIN);
        VValue below = compare_integers(p, CC_LT, bound, low);
        bound.wire = emit(p, OP_MUX, FLAG_PURE, 0, low.wire, bound.wire, below.wire, 0);
    }
    bound.type = VT_INT;
    return bound;
}

static VValue relative_index(VParser *p, VValue index, VValue length) {
    VValue negative = compare(p, CC_LT, index, constant(p, VT_INT, 0));
    VValue from_end = int_op(p, OP_ADD, index, length);
    index.wire = emit(p, OP_MUX, FLAG_PURE, 0, from_end.wire, index.wire, negative.wire, 0);
    return index;
}

static VValue clamp_slice_bound(VParser *p, VValue bound, VValue length) {
    bound = relative_index(p, bound, length);
    VValue zero = constant(p, VT_INT, 0);
    VValue negative = compare(p, CC_LT, bound, zero);
    bound.wire = emit(p, OP_MUX, FLAG_PURE, 0, zero.wire, bound.wire, negative.wire, 0);
    VValue too_far = compare(p, CC_GT, bound, length);
    bound.wire = emit(p, OP_MUX, FLAG_PURE, 0, length.wire, bound.wire, too_far.wire, 0);
    return bound;
}

static VValue copy_array_storage(VParser *p, VValue source, VValue length, VValue capacity, VValue owner);

static VValue slice_value(VParser *p, VValue array, VValue start, VValue end, VValue length,
                          bool to_end, bool copy_fixed, int at) {
    if (underlying(array.type) == VT_STRING) return slice_string(p, array, start, end, length, to_end, at);
    VType element = array_of(array.type).element;
    VValue relative = {.type = VT_USIZE, .wire = op(p, OP_MUL, start.wire,
                                                    constant(p, VT_USIZE, element_stride(element)).wire)};
    uint16_t data = op(p, OP_ADD, array_data(p, array), relative.wire);
    VValue offset = int_op(p, OP_ADD, load_field(p, array, &array_offset_field), relative);
    VType type = array_of(array.type).length ? array_tag(element, 0, at) : array.type;
    VValue result = stack_value(p, type, reserve_stack(p, V_ARRAY_HEADER, 8));
    VValue size = int_op(p, OP_SUB, end, start);
    if (array.fixed_slice || (copy_fixed && array_of(array.type).length)) {
        /* Propagated fixed slices and resliced views own their elements. */
        init_array_capacity(p, result, data, size, size, offset, constant(p, array_flags_type, 0));
        result = copy_array_storage(p, result, size, size, p->array_scope);
        result.writable = array.writable || !borrows_array(element);
        if (result.writable) {
            init_array_owner(p, result, p->array_scope);
            result.array_binding = result.wire + 1;
        }
        p->array_scope_used = true;
        return result;
    }
    VValue flags = array_flags(p, array);
    flags.wire = op(p, OP_OR, flags.wire, constant(p, array_flags_type, V_ARRAY_IS_SLICE).wire);
    init_array_capacity(p, result, data, size, size, offset, flags);
    VValue marker = share_array_backing(p, result, array);
    uint32_t marked = label(p);
    branch(p, OP_BRZ, marker.wire, marked);
    store_field(p, marker, &array_has_slices, constant(p, VT_BOOL, 1));
    mark(p, marked);
    result.writable = array.writable;
    result.slice_view = true;
    result.fixed_slice = array_of(array.type).length != 0;
    init_array_owner(p, result, result.writable ? p->array_scope : constant(p, VT_POINTER, 0));
    if (result.writable) {
        result.array_binding = result.wire + 1;
        p->array_scope_used = true;
    }
    return result;
}

static VValue bounds_fallback(VParser *p, VValue value, uint32_t missing, int at, const char *failure);
static void propagate_bounds(VParser *p, VValue present, int at, const char *message);

static VValue slice_collection(VParser *p, VValue array, VValue start, bool gated, int at) {
    VValue length = collection_length(p, array, at);
    bool to_end = kind(p) == ']';
    VValue end = to_end ? length : collection_bound(p, expression(p, 1), at);
    expect(p, ']', "']' after slice bounds");
    bool propagate = !gated && !p->lex.newline_before && take(p, '!');
    bool fallback = !gated && !propagate && take(p, V_OR_BLOCK);
    uint32_t missing = fallback ? label(p) : 0;
    if (gated) {
        start = clamp_slice_bound(p, start, length);
        if (!to_end) {
            end = clamp_slice_bound(p, end, length);
            VValue reversed = compare(p, CC_LT, end, start);
            end.wire = emit(p, OP_MUX, FLAG_PURE, 0, start.wire, end.wire, reversed.wire, 0);
        }
    } else {
        uint16_t nonnegative = compare(p, CC_GE, start, constant(p, VT_INT, 0)).wire;
        uint16_t ordered = compare(p, CC_LE, start, end).wire;
        uint16_t in_range = compare(p, CC_LE, end, length).wire;
        VValue valid = {.type = VT_BOOL, .wire = op(p, OP_AND, nonnegative, op(p, OP_AND, ordered, in_range))};
        if (fallback) branch(p, OP_BRZ, valid.wire, missing);
        else if (propagate) propagate_bounds(p, valid, at, "slice out of range");
        else guard_or_panic(p, valid.wire, "slice out of range");
    }
    VValue value = slice_value(p, array, start, end, length, to_end, propagate || fallback, at);
    return fallback ? bounds_fallback(p, value, missing, at, "slice out of range") : value;
}

static VValue subscript_expression(VParser *p, int at) {
    VValue index = expression(p, 1);
    index.type = underlying(index.type);
    if (int128_type(index.type)) {
        VInt128 bits = int128_parts(p, index);
        /* Never truncate a large index into the valid range. Preserve
         * representable signed indexes for relative indexing. */
        bool signed_index = index.type == VT_I128;
        uint16_t high = signed_index ? op(p, OP_ASR, bits.lo, word_constant(p, 63)) : word_constant(p, 0);
        uint16_t fits = word_compare(p, CC_EQ, bits.hi, high);
        return (VValue){.type = signed_index ? VT_I64 : VT_USIZE,
                        .wire = word_select(p, fits, bits.lo, word_constant(p, INT64_MAX))};
    }
    if (!integer_width(index.type)) cf_die(at, "V: an index must be an integer");
    return index;
}

static uint16_t subscript_in_bounds(VParser *p, VValue index, VValue length) {
    VValue nonnegative = compare_integers(p, CC_GE, index, constant(p, VT_INT, 0));
    VValue in_range = compare_integers(p, CC_LT, index, length);
    return op(p, OP_AND, nonnegative.wire, in_range.wire);
}

static uint16_t index_in_bounds(VParser *p, VValue collection, VValue index, int at) {
    return subscript_in_bounds(p, index, collection_length(p, collection, at));
}

static void check_index_bounds(VParser *p, VValue collection, VValue index, int at) {
    if (array_type(collection.type) && p->direct_array_access) return;
    guard_or_panic(p, index_in_bounds(p, collection, index, at), "index out of range");
}

static VValue optional_index(VParser *p, VValue collection, VValue index, int at) {
    VType element = array_type(collection.type) ? array_of(collection.type).element : VT_BYTE;
    VType option = option_type(element) ? element : option_tag(p, element, at);
    uint32_t missing = label(p), done = label(p);
    branch(p, OP_BRZ, index_in_bounds(p, collection, index, at), missing);
    VJoin join = {.slot = WIRE_NONE};
    VValue value = load_element(p, collection, index);
    store_join_value(p, &join, coerce(p, option, value, at, false), at);
    jump(p, done);
    mark(p, missing);
    store_join_value(p, &join, pack_option(p, option, (VValue){.type = VT_NONE}, at), at);
    mark(p, done);
    return join_value(p, join);
}

static VValue map_entry_value(VParser *p, VValue map, VValue key, bool optional, int at) {
    const VRecord *type = record_of(map.type);
    VValue index;
    if (p->comptime_field && underlying(key.type) == VT_STRING && !key.string_size) {
        uint16_t id = record_helper(map.type, V_MAP_INDEX, at);
        index = call(p, OP_CORE_CALL, id, VT_INT, (VValue[]){map, key}, 2, 2);
    } else {
        index = map_key_index(p, key, load_field(p, map, &type->fields[0]));
    }
    VValue values = load_field(p, map, &type->fields[1]);
    VType payload = array_of(values.type).element;
    VType option = optional ? option_tag(p, payload, at) : VT_VOID;
    uint32_t missing = label(p), done = label(p);
    branch(p, OP_BRNZ, compare(p, CC_LT, index, constant(p, VT_INT, 0)).wire, missing);
    VJoin join = {.slot = WIRE_NONE};
    VValue value = load_element(p, values, index);
    if (array_type(value.type) && !array_of(value.type).length) value = snapshot_array(p, value);
    store_join_value(p, &join, option ? pack_option(p, option, value, at) : value, at);
    jump(p, done);
    mark(p, missing);
    value = option ? pack_option(p, option, (VValue){.type = VT_NONE}, at) : default_value(p, payload);
    store_join_value(p, &join, value, at);
    mark(p, done);
    return join_value(p, join);
}

static VValue propagate_index(VParser *p, VValue option, int at, const char *message);

static VValue map_index(VParser *p, VValue map, int at) {
    VType type = array_of(record_of(map.type)->fields[0].type).element;
    VValue key = coerce(p, type, typed_expression(p, 1, type), at, false);
    expect(p, ']', "']' after map key");
    if (!p->lex.newline_before && take(p, '!'))
        return propagate_index(p, map_entry_value(p, map, key, true, at), at, "map key does not exist");
    bool guard = kind(p) == '{' && p->depth == p->guard_depth;
    VType payload = array_of(record_of(map.type)->fields[1].type).element;
    /* For optional values a missing key already yields none. Wrapping the
     * lookup again would make a stored none count as a successful read. */
    bool optional = !option_type(payload) && (kind(p) == V_OR_BLOCK || kind(p) == '?' || guard);
    VValue value = map_entry_value(p, map, key, optional, at);
    if (map_type(value.type)) value.writable = map.writable;
    return value;
}

static VValue read_map_reference(VParser *p, VValue reference, VType target) {
    guard_or_panic(p, reference.wire, "cannot dereference a nil map reference");
    reference.type = target;
    return reference;
}

static VValue mutable_map_reference(VParser *p, VValue reference, VType target) {
    VValue map = read_map_reference(p, reference, target);
    map.writable = true;
    return map;
}

static VValue scalar_pointer_index(VParser *p, VValue pointer, int at) {
    if (!p->unsafe) cf_die(at, "V: indexing a %s pointer requires unsafe",
                           byte_pointer(pointer.type) ? "byte" : "scalar");
    VValue index = expression(p, 1);
    expect(p, ']', "']' after pointer index");
    return offset_scalar_pointer(p, pointer, index, OP_ADD, at);
}

static int index_method(VParser *p, VValue receiver, bool setter, int at) {
    receiver.type = method_receiver_type(receiver.type);
    if (!record_type(receiver.type) || map_type(receiver.type)) return -1;
    VToken name = {.text = setter ? CF_STR_LIT("[]=") : CF_STR_LIT("[]"), .line = at};
    int id = find_method(p, receiver, name, false);
    if (id >= 0 && parameter_bit(functions[id].mutable_params, 0) && !receiver.writable)
        cf_die(at, "V: index operator requires a mutable receiver");
    return id;
}

static void set_slice_part(VParser *p, VValue part, CfStr name, VValue value, int at) {
    const VRecord *record = record_of(part.type);
    int index = field_index(record, name);
    if (index < 0 || record->fields[index].type != value.type)
        cf_die(at, "V: incompatible builtin SliceIndex layout");
    store_field(p, part, &record->fields[index], value);
}

static VValue index_argument(VParser *p, VType type, int at) {
    bool multiple = array_type(type) && !array_of(type).length;
    VType element = multiple ? array_of(type).element : type;
    if (!record_type(element) || record_of(element)->module != V_BUILTIN_NAMESPACE ||
        strcmp(record_of(element)->name, "SliceIndex"))
        return coerce(p, type, typed_expression(p, 1, type), at, false);
    size_t base = array_items.count;
    do {
        VValue part = default_value(p, element);
        VValue low = {0};
        if (kind(p) != V_RANGE) low = coerce(p, VT_INT, expression(p, 1), at, false);
        if (take(p, V_RANGE)) {
            VValue yes = constant(p, VT_BOOL, 1);
            set_slice_part(p, part, CF_STR_LIT("is_range"), yes, at);
            if (low.type) {
                set_slice_part(p, part, CF_STR_LIT("has_low"), yes, at);
                set_slice_part(p, part, CF_STR_LIT("low"), low, at);
            }
            if (kind(p) != ',' && kind(p) != ']') {
                VValue high = coerce(p, VT_INT, expression(p, 1), at, false);
                set_slice_part(p, part, CF_STR_LIT("has_high"), yes, at);
                set_slice_part(p, part, CF_STR_LIT("high"), high, at);
            }
        } else {
            set_slice_part(p, part, CF_STR_LIT("value"), low, at);
        }
        if (!multiple) return part;
        collect_array_item(p, part, element, at);
    } while (take(p, ',') && kind(p) != ']');
    return finish_array_items(p, type, base);
}

static VValue invoke_index_getter(VParser *p, int id, VValue receiver, VValue index, int at) {
    VValue args[] = {
        operator_argument(p, functions[id].params[0], receiver, at),
        coerce(p, functions[id].params[1], index, at, false),
    };
    return invoke_function(p, id, args, at);
}

static VValue lower_subscript(VParser *p, VValue collection, bool gated, bool byte_address, int at) {
    int getter = gated ? -1 : index_method(p, collection, false, at);
    if (getter >= 0) {
        VValue index = index_argument(p, functions[getter].params[1], at);
        expect(p, ']', "']' after index");
        return invoke_index_getter(p, getter, collection, index, at);
    }
    VType scalar = indexed_pointer_target(collection.type);
    if (!gated && scalar)
        return load_field(p, scalar_pointer_index(p, collection, at),
                          &(VField){.type = scalar});
    VType target = array_pointer_target(collection.type);
    if (target) {
        guard_or_panic(p, collection.wire, "nil array reference");
        collection.type = target;
    }
    VType map = map_pointer_target(collection.type);
    if (!gated && map) {
        if (!p->unsafe) cf_die(at, "V: indexing a map pointer requires unsafe");
        collection = read_map_reference(p, collection, map);
    }
    if (!gated && map_type(collection.type)) return map_index(p, collection, at);
    if (!array_type(collection.type) && underlying(collection.type) != VT_STRING)
        cf_die(at, "V: indexing requires an array or a string");
    if (take(p, V_RANGE)) return slice_collection(p, collection, constant(p, VT_INT, 0), gated, at);
    VValue index = subscript_expression(p, at);
    if (take(p, V_RANGE)) return slice_collection(p, collection, collection_bound(p, index, at), gated, at);
    expect(p, ']', "']' after index");
    if (gated) index = relative_index(p, collection_bound(p, index, at), collection_length(p, collection, at));
    if (byte_address) {
        if (!p->unsafe) check_index_bounds(p, collection, index, at);
        return (VValue){.type = typed_pointer_tag(VT_BYTE, 1, at),
                        .wire = op(p, OP_ADD, collection.wire, index.wire)};
    }
    if (!p->lex.newline_before && take(p, '!'))
        return propagate_index(p, optional_index(p, collection, index, at), at, NULL);
    if (kind(p) == V_OR_BLOCK || kind(p) == '?' || (kind(p) == '{' && p->depth == p->guard_depth))
        return optional_index(p, collection, index, at);
    check_index_bounds(p, collection, index, at);
    VValue value = load_element(p, collection, index);
    value = temporary_sum_receiver(p, value);
    if (underlying(value.type) == VT_STRING) value.string_binding = V_STRING_MEMBER;
    return value;
}

static VValue indexed_value(VParser *p, VValue collection, bool gated, int at) {
    return lower_subscript(p, collection, gated, false, at);
}

static VValue string_index_address(VParser *p, VValue text, int at) {
    if (underlying(text.type) != VT_STRING) cf_die(at, "V: expected a string before byte index");
    VValue value = lower_subscript(p, text, false, true, at);
    if (pointer_type(value.type)) return value;
    /* A slice is itself a string, so its address needs a separate cell. */
    return allocate_string_reference(p, value, typed_pointer_tag(value.type, 1, at), at);
}

static VValue map_entry_address(VParser *p, VValue map, VValue key, bool insert);

static VValue map_element_reference(VParser *p, VValue map, int at) {
    if (!p->unsafe) cf_die(at, "V: taking the address of map values requires unsafe");
    const VRecord *record = record_of(map.type);
    VType type = array_of(record->fields[0].type).element;
    VValue key = coerce(p, type, typed_expression(p, 1, type), at, false);
    expect(p, ']', "']' after map key");
    VType element = array_of(record->fields[1].type).element;
    VType pointer = typed_pointer_tag(element, 1, at);
    if (!take(p, V_OR_BLOCK)) {
        VValue address = map_entry_address(p, map, key, false);
        if (array_type(element)) address = load_field(p, address, &(VField){.type = element});
        address.type = pointer;
        return address;
    }
    VValue index = map_key_index(p, key, load_field(p, map, &record->fields[0]));
    uint32_t missing = label(p);
    branch(p, OP_BRNZ, compare(p, CC_LT, index, constant(p, VT_INT, 0)).wire, missing);
    VValue values = load_field(p, map, &record->fields[1]);
    VValue address = array_type(element) ? load_element(p, values, index) : element_address(p, values, index);
    address.type = pointer;
    return bounds_fallback(p, address, missing, at, "map key does not exist");
}

static VValue array_element_reference(VParser *p, VValue array, int at) {
    for (;;) {
        if (map_type(array.type)) return map_element_reference(p, array, at);
        if (!array_type(array.type)) cf_die(at, "V: taking an indexed address requires an array");
        VType element = array_of(array.type).element;
        VValue index = subscript_expression(p, at);
        expect(p, ']', "']' after array index");
        bool fallback = take(p, V_OR_BLOCK);
        uint32_t missing = fallback ? label(p) : 0;
        if (fallback) branch(p, OP_BRZ, index_in_bounds(p, array, index, at), missing);
        else check_index_bounds(p, array, index, at);
        VValue address = array_type(element) ? load_element(p, array, index) : element_address(p, array, index);
        if (take(p, '[')) {
            array = address;
            continue;
        }
        if (array_type(element)) address = mutable_argument(p, address);
        address.type = typed_pointer_tag(element, 1, at);
        if (underlying(element) == VT_BYTE)
            address.buffer_capacity = int_op(p, OP_SUB, array_capacity(p, array), index).wire + 1;
        return fallback ? bounds_fallback(p, address, missing, at, "index out of range") : address;
    }
}

#include "narrowing.inc"

/* Find selector addresses before lowering and identify locals that need stable storage. */
static bool scan_address_path(VLexer *lex, VToken *root, bool *field, unsigned depth) {
    if (depth == V_MAX_DEPTH) return false;
    if (lex->token.kind == '(') {
        v_advance(lex);
        if (!scan_address_path(lex, root, field, depth + 1) || lex->token.kind != ')') return false;
        v_advance(lex);
    } else {
        if (depth && lex->token.kind == '*') v_advance(lex);
        if (lex->token.kind != V_NAME) return false;
        *root = lex->token;
        v_advance(lex);
        if (lex->token.kind == '(' && lex->token.line == root->line && !v_skip_group(lex, '('))
            return false;
    }
    while (lex->token.kind == '.' || lex->token.kind == '[') {
        *field = lex->token.kind == '.';
        if (!*field) {
            if (!v_skip_group(lex, '[')) return false;
            continue;
        }
        v_advance(lex);
        if (lex->token.kind == '$') {
            v_advance(lex);
            if (lex->token.kind != '(' || !v_skip_group(lex, '(')) return false;
        } else {
            if (!word_token(lex->token)) return false;
            v_advance(lex);
        }
    }
    if (*field && lex->token.kind == '?') v_advance(lex);
    return true;
}

typedef struct {
    VValue base;
    VField field;
    const char *storage_error;
    bool fixed_array_on_stack;
} VAddressPath;

static VValue checked_option(VParser *p, VValue value, int at, bool fallback, bool discard);

static VAddressPath address_path(VParser *p, bool indexed_fields, bool mutable_argument, int at) {
    VAddressPath path = {0};
    bool reflected_field = false;
    if (take(p, '(')) {
        enter(p);
        path = address_path(p, indexed_fields, mutable_argument, at);
        expect(p, ')', "')' after addressed expression");
        p->depth--;
    } else {
        bool dereference = take(p, '*');
        if (kind(p) == V_NAME && peek(p) == '(') {
            path.base = operand(p);
            if (!accessible_pointer_target(p, path.base.type, at))
                cf_die(at, "V: taking the address of a field returned by a call requires a reference");
        } else {
            VToken name = expect(p, V_NAME, "a variable name");
            int local = find_local(p, name.text);
            const VGlobal *global = local < 0 ? visible_global(p, name.text) : NULL;
            const VConstant *preset = local < 0 && !global ? unqualified_constant(p, name, -1) : NULL;
            if (local >= 0) {
                path.base = local_value(p, local);
                path.fixed_array_on_stack = true;
            } else if (global && !global->c_initializer.kind) {
                path.base = array_type(global->type) || !record_type(global->type)
                    ? global_value(p, global) : global_address(p, global);
                path.base.type = global->type;
                path.base.writable = true;
            } else if (preset && record_type(preset->type) && runtime_constant(preset)) {
                path.base = call(p, OP_CORE_CALL, preset->getter, preset->type, NULL, 0, 0);
            } else {
                cf_die(at, "V: taking a field address requires a variable or a stored constant");
            }
        }
        if (dereference) {
            VType target = accessible_pointer_target(p, path.base.type, at);
            if (!record_type(target) && !array_type(target))
                cf_die(at, "V: taking a field address through a pointer requires a struct or array reference");
            guard_or_panic(p, path.base.wire, "cannot dereference a nil reference");
            path.base.type = target;
            path.base.writable = true;
        }
    }
    while (kind(p) == '.' || (indexed_fields && kind(p) == '[')) {
        reflected_field = false;
        if (path.field.type) path.base = load_field(p, path.base, &path.field);
        path.field = (VField){0};
        path.base = narrowed_record_storage(p, narrow_option_member(p, path.base), at);
        VType target = accessible_pointer_target(p, path.base.type, at);
        if (target) {
            guard_or_panic(p, path.base.wire, "cannot dereference a nil reference");
            path.base.type = target;
            path.base.writable = true;
            path.storage_error = NULL;
        }
        if (take(p, '[')) {
            VType type = path.base.type;
            if (map_type(type)) {
                if (!p->unsafe) cf_die(at, "V: taking the address of map values requires unsafe");
                const VRecord *map = record_of(type);
                VType key_type = array_of(map->fields[0].type).element;
                VValue key = coerce(p, key_type, typed_expression(p, 1, key_type), at, false);
                expect(p, ']', "']' after map key");
                VValue address = map_entry_address(p, path.base, key, false);
                path.base = load_field(p, address, &(VField){.type = array_of(map->fields[1].type).element,
                                                             .mutable = true});
                continue;
            }
            if (!array_type(type)) cf_die(at, "V: taking an indexed field address requires an array or map");
            VArrayType array = array_of(type);
            if (!path.storage_error && !pointer_type(array.element)) {
                if (array.length && path.fixed_array_on_stack)
                    path.storage_error = "taking the address of fixed array elements requires unsafe";
                else if (!array.length && path.base.writable)
                    path.storage_error = "taking the address of mutable array elements requires unsafe";
            }
            VValue index = subscript_expression(p, at);
            expect(p, ']', "']' after array index");
            check_index_bounds(p, path.base, index, at);
            path.base = load_element(p, path.base, index);
            continue;
        }
        expect(p, '.', "'.' before field");
        path.fixed_array_on_stack = false;
        const VField *reflected = NULL;
        VToken member = field_selector(p, "a field name after '.'", &reflected);
        if (underlying(path.base.type) == VT_STRING && cf_str_eq(member.text, CF_STR_LIT("str")) && take(p, '[')) {
            path.base.type = typed_pointer_tag(VT_BYTE, 1, at);
            path.base = scalar_pointer_index(p, path.base, member.line);
            path.field.type = VT_BYTE;
            break;
        }
        if (p->unsafe && array_type(path.base.type) && !array_of(path.base.type).length) {
            /* Take the field address in the binding, not its read snapshot. */
            if (path.base.array_binding) path.base.wire = path.base.array_binding - 1;
            path.base.type = VT_ARRAY_VIEW;
        }
        if (!record_type(path.base.type))
            cf_die(member.line, "V: address-taking requires an inline struct field");
        const VRecord *owner = select_field(record_of(path.base.type), member, &path.field);
        if (!owner) cf_die(member.line, "V: unknown field '%.*s'", CF_STR_FMT(member.text));
        reflected_field = check_reflected_field_access(p, owner, &path.field, reflected, member.line);
        resolve_interface_field(p, &path.base, &path.field);
    }
    if (option_type(path.field.type)) {
        VValue option = record_at(p, path.base, path.field.type, path.field.offset);
        if (find_narrowing(p->narrowing, option.wire, false))
            cf_die(at, "V: cannot take the address of a narrowed option field");
        if (take(p, '?')) {
            const VField *payload = &record_of(option.type)->fields[0];
            option.writable = path.base.writable && path.field.mutable;
            if (mutable_argument && reflected_field && option.writable && payload->type) {
                /* A reflected decoder can initialize an absent payload in
                 * place. Never overwrite an existing value on a later call. */
                uint32_t ready = label(p);
                branch(p, OP_BRNZ, load_field(p, option, &sum_tag_field).wire, ready);
                store_field(p, option, payload, default_value(p, payload->type));
                store_field(p, option, &sum_tag_field, constant(p, VT_INT, 1));
                mark(p, ready);
            } else {
                (void)checked_option(p, option, at, false, false);
            }
            path.field = *payload;
            path.base = option;
        }
    }
    return path;
}

static VValue mutable_field_address(VParser *p, VType type, int at) {
    VAddressPath path = address_path(p, true, true, at);
    if (!path.base.writable || !path.field.mutable || path.field.type != type)
        cf_die(at, "V: mut argument must be a mutable field of type %s", type_name(type));
    if (!p->unsafe && path.storage_error) cf_die(at, "V: %s", path.storage_error);
    return record_at(p, path.base, VT_POINTER, path.field.offset);
}

static VValue addressable_array_field(VParser *p, VValue base, const VField *field, int at) {
    VValue value = load_field(p, base, field);
    if (!array_of(field->type).length && has_runtime()) {
        /* Dynamic arrays in immutable fields and sum payloads can use a
         * shared, read-only empty header. A reference needs a private
         * binding so that writes through it reach the original field. */
        value.array_slot = record_at(p, base, VT_POINTER, field->offset).wire + 1;
        value.element_owner = application_allocations(p, at).wire + 1;
        value = mutable_argument(p, value);
    }
    return value;
}

static VValue field_address(VParser *p, bool indexed_fields, int at) {
    VAddressPath path = address_path(p, indexed_fields, false, at);
    VField field = path.field;
    if (!p->unsafe && path.storage_error) cf_die(at, "V: %s", path.storage_error);
    if (!indexed_fields && underlying(field.type) == VT_STRING && take(p, '['))
        return string_index_address(p, load_field(p, path.base, &field), at);
    if (field.sized_string && (path.base.writable || p->unsafe)) {
        /* A write through &string can replace the pointer independently. */
        VField size = {.type = VT_INT, .offset = field.offset + cf_type_size(abi_type(VT_POINTER))};
        store_field(p, path.base, &size, constant(p, VT_INT, -1));
    }
    VValue value = array_type(field.type) && !field.array_binding
        ? addressable_array_field(p, path.base, &field, at)
        : record_at(p, path.base, field.type, field.offset);
    if (!indexed_fields && take(p, '[')) return array_element_reference(p, value, at);
    if (field.inline_array && has_runtime()) {
        VValue size = constant(p, VT_USIZE, V_ARRAY_HEADER);
        VValue storage = allocate_application(p, size, 8, "array field references", at);
        copy_bytes(p, storage, value, V_ARRAY_HEADER);
        value.wire = storage.wire;
    }
    value.type = typed_pointer_tag(value.type, 1, at);
    value.writable = false;
    return value;
}

static VValue constant_array_address(VParser *p, const VConstant *value, int at) {
    VType reference = typed_pointer_tag(value->type, 1, at);
    if (value->process_arguments || runtime_constant(value)) {
        /* Use the original application-owned array, before constant_value copies it. */
        VValue array = value->process_arguments ? program_arguments(p)
            : call(p, OP_CORE_CALL, value->getter, value->type, NULL, 0, 0);
        array.type = reference;
        return array;
    }
    if (!value->array_header_plus_one) {
        uint32_t offset = reserve_global_storage(value->type, V_ARRAY_HEADER, at);
        constants.data[value - constants.data].array_header_plus_one = offset + 1;
    }
    VValue header = {.type = value->type, .wire = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0,
        WIRE_NONE, WIRE_NONE, WIRE_NONE, value->array_header_plus_one - 1)};
    uint32_t ready = label(p);
    branch(p, OP_BRNZ, load_field(p, header, &array_field_owner).wire, ready);
    VValue owner = application_allocations(p, at);
    if (c_abi_scalar(underlying(array_of(value->type).element))) {
        /* Share the storage used for &constant[index]. */
        VValue data = constant_array_data(p, value, at);
        init_array(p, header, data.wire, constant(p, VT_INT, value->array_count));
        init_array_owner(p, header, owner);
    } else {
        VValue array = transfer_array_value(p, constant_value(p, value), owner);
        store_array_binding(p, header, array, owner);
    }
    mark(p, ready);
    header.type = reference;
    return header;
}

/* Typed callback references retain the current function value. Keep the
 * variable address itself for voidptr comparisons and translated code. */
static VValue callback_reference(VParser *p, VValue fn, int at) {
    VValue size = constant(p, VT_USIZE, cf_type_size(abi_type(fn.type)));
    VValue slot = allocate_application(p, size, storage_alignment(fn.type), "callback references", at);
    store_field(p, slot, &(VField){.type = fn.type}, fn);
    slot.type = typed_pointer_tag(fn.type, 1, at);
    return slot;
}

static VValue variable_address(VParser *p, int at) {
    if (take(p, '*')) {
        VValue pointer = prefix(p);
        if (!pointer_type(pointer.type)) cf_die(at, "V: expected a pointer after &*");
        return pointer;
    }
    if (kind(p) == V_CSTRING) {
        VValue text = operand(p);
        expect(p, '[', "'[' after C string address");
        return scalar_pointer_index(p, text, at);
    }
    VLexer after = p->lex;
    VToken root;
    bool field = false;
    bool path = scan_address_path(&after, &root, &field, 0);
    if (path && field) return field_address(p, true, at);
    if (path && kind(p) == '(' && find_local(p, root.text) >= 0 && after.token.kind != '[') {
        v_advance(&p->lex);
        VValue address = variable_address(p, at);
        expect(p, ')', "')' after addressed variable");
        return address;
    }
    if (path && kind(p) == '(') {
        VLexer inner = p->lex;
        v_advance(&inner);
        if (inner.token.kind == V_NAME) {
            v_advance(&inner);
            if (inner.token.kind == '[') {
                v_advance(&p->lex);
                VValue address = variable_address(p, at);
                expect(p, ')', "')' after indexed address");
                return address;
            }
        }
    }
    if (take(p, '(')) {
        VValue pointer = expression(p, 1);
        expect(p, ')', "')' after pointer expression");
        if (!path && (record_type(pointer.type) || array_type(pointer.type))) {
            VType type = pointer.type;
            if (array_type(type))
                pointer = retain_local_array(p, pointer, at, false);
            else if (!pointer.stable_record)
                pointer = retain_record_storage(p, pointer, at);
            if (take(p, '[')) return array_element_reference(p, pointer, at);
            pointer.type = typed_pointer_tag(type, 1, at);
            pointer.writable = false;
            return pointer;
        }
        if (!indexed_pointer_target(pointer.type)) cf_die(at, "V: expected an indexable pointer");
        expect(p, '[', "'[' after pointer expression");
        return scalar_pointer_index(p, pointer, at);
    }
    VLexer begin = p->lex;
    VToken name = expect(p, V_NAME, "a variable name");
    int local = find_local(p, name.text);
    if (local >= 0) {
        if (p->locals[local].element_borrow)
            cf_die(at, "V: a local array element reference can only be dereferenced");
        if (p->locals[local].element_ref && uses_mutable_cell(p->locals[local].type) &&
            kind(p) != '[' && kind(p) != '.') {
            if (!p->unsafe) cf_die(at, "V: taking a scalar address requires unsafe");
            VType type = p->locals[local].type;
            VValue address = read_slot(p, VT_POINTER, local);
            address.type = typed_pointer_tag(type, 1, at);
            address.buffer_capacity = constant(p, VT_INT, cf_type_size(abi_type(type))).wire + 1;
            return address;
        }
        if (underlying(p->locals[local].type) == VT_STRING && kind(p) != '.') {
            if (!take(p, '[')) return address_string_local(p, (uint16_t)local, at);
            return string_index_address(p, local_value(p, local), at);
        }
        if (p->locals[local].scalar_offset && kind(p) != '[' && kind(p) != '.') {
            VValue address = address_scalar_local(p, &p->locals[local], at);
            address.type = typed_pointer_tag(p->locals[local].type, 1, at);
            address.buffer_capacity = constant(p, VT_INT, cf_type_size(abi_type(p->locals[local].type))).wire + 1;
            return address;
        }
        if (kind(p) == '.') {
            p->lex = begin;
            return field_address(p, false, at);
        }
        VValue value = local_value(p, local);
        if (sum_type(value.type) && p->narrowing) {
            const VNarrowing *fact = find_narrowing(p->narrowing, value.wire, true);
            if (fact && array_type(fact->target) && !array_of(fact->target).length) {
                VType target = fact->target;
                uint32_t index = sum_type_index(value.type, target, fact->spelling, at);
                guard_or_panic(p, compare(p, CC_EQ, load_field(p, value, &sum_tag_field),
                                          constant(p, VT_INT, index)).wire, "sum value changed after a type check");
                value = addressable_array_field(p, value, &record_of(value.type)->fields[index], at);
                if (take(p, '[')) return array_element_reference(p, value, at);
                value.type = typed_pointer_tag(target, 1, at);
                return value;
            }
        }
        value = narrowed_record_storage(p, value, at);
        if (indexed_pointer_target(value.type) && take(p, '[')) return scalar_pointer_index(p, value, at);
        bool indexed = kind(p) == '[';
        VType array = array_pointer_target(value.type);
        if (indexed && array) {
            if (!p->unsafe) cf_die(at, "V: indexing an array pointer requires unsafe");
            guard_or_panic(p, value.wire, "nil array reference");
            value.type = array;
        }
        if (indexed && array_type(value.type) && underlying(array_of(value.type).element) == VT_STRING) {
            VLexer end = p->lex;
            if (v_skip_group(&end, '[') && end.token.kind == '[') {
                v_advance(&p->lex);
                VValue text = indexed_value(p, value, false, at);
                expect(p, '[', "'[' before string byte index");
                return string_index_address(p, text, at);
            }
        }
        bool fixed_argument = indexed && p->pointer_argument_depth == p->depth && array_type(value.type) &&
                              array_of(value.type).length;
        bool short_argument = p->short_record_argument && p->pointer_argument_depth == p->depth &&
                              p->expected_record_reference == underlying(value.type) &&
                              (kind(p) == ',' || kind(p) == ')');
        bool existing_reference = value.stable_record || p->locals[local].borrowed_array ||
                                  (p->locals[local].array_parameter && !indexed && has_runtime()) ||
                                  (indexed ? p->locals[local].array_parameter || fixed_argument
                                          : value.addressable_record || short_argument);
        if ((!p->unsafe && !existing_reference) || (!record_type(value.type) && !array_type(value.type)))
            cf_die(at, "V: taking a local struct or array address requires unsafe");
        if (take(p, '[')) return array_element_reference(p, value, at);
        value = mutable_argument(p, value);
        value.type = typed_pointer_tag(value.type, 1, at);
        if (!record_type(single_pointer_target(value.type))) value.writable = false;
        return value;
    }
    const VGlobal *global = visible_global(p, name.text);
    if (cf_str_eq(name.text, CF_STR_LIT("C")) && kind(p) == '.') {
        /* &C.extern_array[i] / &C.extern_scalar for @[c_extern] globals. */
        VLexer look = p->lex;
        v_advance(&look);
        const VGlobal *cg = look.token.kind == V_NAME ? find_global(current_module(p), look.token.text) : NULL;
        if (cg && cg->c_extern) {
            p->lex = look;
            v_advance(&p->lex);
            VValue address = global_address(p, cg);
            if (take(p, '[')) {
                if (!array_type(cg->type) || !array_of(cg->type).length)
                    cf_die(at, "V: extern array index in address-of requires a fixed-size array");
                VType element = array_of(cg->type).element;
                VValue index = subscript_expression(p, at);
                expect(p, ']', "']' after extern array index");
                VValue length = constant(p, VT_INT, array_of(cg->type).length);
                guard_or_panic(p, subscript_in_bounds(p, index, length), "extern array index out of range");
                address.wire = offset_elements(p, address.wire, index, element);
                address.type = typed_pointer_tag(element, 1, at);
                return address;
            }
            address.type = typed_pointer_tag(cg->type, 1, at);
            return address;
        }
    }
    if (global && global->c_initializer.kind) return global_address(p, global);
    if (global && kind(p) == '.') {
        p->lex = begin;
        return field_address(p, false, at);
    }
    if (global && (record_type(global->type) || callback_type(global->type) ||
                   underlying(global->type) == VT_STRING || c_abi_scalar(underlying(global->type)))) {
        VValue address = global_address(p, global);
        address.type = typed_pointer_tag(global->type, 1, at);
        return address;
    }
    if (!global) {
        int function = find_function(p, current_module(p), name.text, VT_VOID);
        if (function >= 0) {
            VValue fn = function_reference(p, function, name);
            VType expected = expected_expression_type(p);
            if (option_type(expected)) expected = record_of(expected)->fields[0].type;
            VType target = single_pointer_target(expected);
            if (!callback_type(target)) return fn;
            return callback_reference(p, coerce(p, target, fn, at, false), at);
        }
        int imported = v_find_import(&p->program->files[p->file], name.text, true);
        const VConstant *value = unqualified_constant(p, name, imported);
        if (value && value->aliased_constant) value = &constants.data[value->aliased_constant - 1];
        if (value && kind(p) != '[' && kind(p) != '.' &&
            (c_abi_scalar(underlying(value->type)) || c_pointer(value->type))) {
            uint32_t offset;
            if (runtime_constant(value)) {
                /* Trigger lazy initialization before exposing the scalar cell. */
                call(p, OP_CORE_CALL, value->getter, value->type, NULL, 0, 0);
                offset = value->value_offset;
            } else if (value->static_storage_plus_one) {
                offset = value->static_storage_plus_one - 1;
            } else {
                offset = reserve_global_storage(value->type, cf_type_size(abi_type(value->type)), at);
                initialize_scalar_storage(underlying(value->type), offset, value->value);
                constants.data[value - constants.data].static_storage_plus_one = offset + 1;
            }
            return (VValue){.type = typed_pointer_tag(value->type, 1, at),
                            .wire = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, offset)};
        }
        if (value && kind(p) != '[' && kind(p) != '.' && array_type(value->type) && !array_of(value->type).length)
            return constant_array_address(p, value, at);
        if (value && kind(p) == '[' && array_type(value->type) && !runtime_constant(value)) {
            VType element = array_of(value->type).element;
            VValue length = constant(p, VT_INT, value->array_count);
            VValue data = constant_array_data(p, value, at);
            expect(p, '[', "'[' after constant array");
            VValue index = subscript_expression(p, at);
            expect(p, ']', "']' after constant array index");
            guard_or_panic(p, subscript_in_bounds(p, index, length), "constant array index out of range");
            return (VValue){.type = typed_pointer_tag(element, 1, at),
                            .wire = offset_elements(p, data.wire, index, element)};
        }
        if (value && kind(p) != '[' && kind(p) != '.' &&
            runtime_constant(value) && record_type(value->type)) {
            VValue address = call(p, OP_CORE_CALL, value->getter, value->type, NULL, 0, 0);
            address.type = typed_pointer_tag(value->type, 1, at);
            return address;
        }
    }
    if (!global || !array_type(global->type)) cf_die(at, "V: address-taking currently requires a global array");
    if (kind(p) != '[') {
        VValue address = array_of(global->type).length
            ? new_array_binding(p, global_value(p, global), application_allocations(p, at))
            : global_address(p, global);
        address.type = typed_pointer_tag(global->type, 1, at);
        return address;
    }
    expect(p, '[', "'[' after global array");
    VValue index = subscript_expression(p, at);
    expect(p, ']', "']' after global array index");
    VValue array = global_value(p, global);
    VValue length = array_length(p, array);
    guard_or_panic(p, subscript_in_bounds(p, index, length), "global array index out of range");
    VArrayType type = array_of(global->type);
    VType pointer = typed_pointer_tag(type.element, 1, at);
    return (VValue){.type = pointer, .wire = offset_elements(p, array_data(p, array), index, type.element)};
}

static void return_result(VParser *p, VValue value, int at);
static void emit_return(VParser *p, VValue value);

static void bind_error(VParser *p, VValue error) {
    uint16_t slot = typed_slot(p, VT_ERROR);
    p->locals[slot] = (VLocal){.name = CF_STR_INIT("err"), .previous = p->local, .type = VT_ERROR, .implicit = true};
    p->local = slot;
    write_slot(p, slot, error);
}

static bool terminal_fallback(VLexer lex) {
    skip_block(&lex);
    return ends_expression(lex.token.kind);
}

static VJoin fallback_join(VParser *p, VType payload, bool discard) {
    VJoin join = {.slot = WIRE_NONE, .discard = discard};
    join.returns_result = p->result_return_depth == p->depth && terminal_fallback(p->lex);
    if (sum_type(payload) && !option_type(payload)) join.expected = payload;
    if (discard) join.type = payload;
    else if (p->expected_branch_depth == p->depth && option_type(p->expected_branch) &&
             terminal_fallback(p->lex)) join.expected = p->expected_branch;
    return join;
}

static bool function_from_test_file(const VParser *p, uint32_t id) {
    const VFile *file = &p->program->files[functions[id].file];
    return file->module == 0 && v_is_test_file(file->path);
}

static bool panic_on_propagation(const VParser *p) {
    if (p->result_type != VT_VOID) return false;
    if (p->in_constant) return true;
    int32_t id = (int32_t)(p->core - g_cf.cores);
    if (id == g_cf.main_core_id) return true;
    if (!p->tests || !function_from_test_file(p, (uint32_t)id) || functions[id].param_count) return false;
    const char *name = p->core->name;
    return !strncmp(name, "test_", 5) || !strcmp(name, "testsuite_begin") ||
           !strcmp(name, "testsuite_end");
}

static void return_option_status(VParser *p, bool present, int at) {
    VValue payload = {.type = present ? VT_VOID : VT_NONE, .wire = WIRE_NONE};
    VValue option = pack_option(p, p->result_type, payload, at);
    copy_record(p, read_slot(p, p->result_type, 0), option);
    emit_return(p, (VValue){.type = VT_VOID, .wire = WIRE_NONE});
}

static VValue check_option_value(VParser *p, VValue value, int at, bool fallback, bool discard, const VValue *channel) {
    const VField *payload = &record_of(value.type)->fields[0];
    VValue tag = load_field(p, value, &sum_tag_field);
    if (!fallback) {
        if (p->in_defer) cf_die(at, "V: error propagation is illegal inside defer");
        /* In a reflected loop, a postfix ? can unwrap a field even when
         * the enclosing function has no option return slot. */
        if ((value.reflected_option && !option_type(p->result_type) && !p->noreturn) ||
            panic_on_propagation(p) || (p->tests && result_type(p->result_type) &&
            function_from_test_file(p, (uint32_t)(p->core - g_cf.cores)))) {
            guard_or_panic(p, tag.wire, "option not set");
            return load_option_payload(p, value);
        }
        if (p->noreturn || !option_type(p->result_type))
            cf_die(at, "V: ? propagation requires a return from an option function");
        uint32_t done = label(p);
        branch(p, OP_BRNZ, tag.wire, done);
        return_option_status(p, false, at);
        mark(p, done);
        return load_option_payload(p, value);
    }

    uint32_t done = label(p), missing = label(p);
    branch(p, OP_BRZ, tag.wire, missing);
    bool empty = payload->type == VT_VOID;
    VJoin join = fallback_join(p, payload->type, discard);
    if (!discard && !empty) store_join_value(p, &join, load_field(p, value, payload), at);
    jump(p, done);
    mark(p, missing);
    int locals = p->local;
    if (channel || find_local(p, CF_STR_LIT("err")) < 0)
        bind_error(p, channel ? load_field(p, *channel, &channel_error) : none_error(p));
    block(p, empty ? NULL : &join);
    p->local = locals;
    mark(p, done);
    return discard || empty ? (VValue){.type = VT_VOID, .wire = WIRE_NONE} : join_value(p, join);
}

static VValue checked_option(VParser *p, VValue value, int at, bool fallback, bool discard) {
    return check_option_value(p, value, at, fallback, discard, NULL);
}

static void propagate_bounds(VParser *p, VValue present, int at, const char *message) {
    if (p->in_defer) cf_die(at, "V: error propagation is illegal inside defer");
    if (result_type(p->result_type)) {
        uint32_t done = label(p);
        branch(p, OP_BRNZ, present.wire, done);
        VValue error = message ? message_error(p, string_constant(p, message), constant(p, VT_INT, 0), at)
                               : none_error(p);
        error.failure = true;
        return_result(p, error, at);
        mark(p, done);
    } else if (panic_on_propagation(p)) {
        guard_or_panic(p, present.wire, message ? message : "index out of range");
    } else {
        cf_die(at, "V: ! propagation requires a result-returning function");
    }
}

static VValue propagate_index(VParser *p, VValue option, int at, const char *message) {
    propagate_bounds(p, load_field(p, option, &sum_tag_field), at, message);
    return load_option_payload(p, option);
}

static VValue checked_result(VParser *p, VValue result, int at, bool fallback, bool discard) {
    if (!result_type(result.type)) cf_die(at, "V: %s requires a result value", fallback ? "or" : "!");
    VType payload = result_payload_type(result.type);
    VValue error = load_field(p, result, &result_error_field);
    uint32_t done = label(p);
    if (!fallback) {
        if (p->in_defer) cf_die(at, "V: error propagation is illegal inside defer");
        branch(p, OP_BRZ, error.wire, done);
        if (result_type(p->result_type)) {
            error.failure = true;
            return_result(p, error, at);
        } else if (panic_on_propagation(p)) {
            failure_exit(p, "V panic: ", error_value(p, error, true));
            emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        } else {
            cf_die(at, "V: ! propagation requires a result-returning function");
        }
        mark(p, done);
        return load_result_payload(p, result);
    }

    uint32_t failed = label(p);
    branch(p, OP_BRNZ, error.wire, failed);
    VJoin join = fallback_join(p, payload, discard);
    if (join.expected || p->bindings) join.fallback_payload = payload;
    if (!discard && payload != VT_VOID) store_join_value(p, &join, load_result_payload(p, result), at);
    jump(p, done);
    mark(p, failed);
    int locals = p->local;
    bind_error(p, error);
    block(p, payload == VT_VOID ? NULL : &join);
    p->local = locals;
    mark(p, done);
    if (discard || payload == VT_VOID) return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
    return join_value(p, join);
}

static VValue channel_try_pop(VParser *p, VValue channel, VType element, int at) {
    expect(p, V_MUT, "'mut' before the try_pop destination");
    unsigned groups = 0;
    while (take(p, '(')) groups++;
    bool addressed = take(p, '&');
    VLexer start = p->lex;
    VToken name = expect(p, V_NAME, "a mutable try_pop destination");
    int index = find_local(p, name.text);
    const VLocal *local = index < 0 ? NULL : &p->locals[index];
    VValue address = {0};
    if (local && kind(p) == '.') {
        p->lex = start;
        address = mutable_field_address(p, element, at);
    } else if (local && local->mutable && array_type(local->type) && array_of(local->type).element == element && take(p, '[')) {
        VValue array = local_value(p, index);
        VValue subscript = subscript_expression(p, at);
        expect(p, ']', "']' after try_pop index");
        check_index_bounds(p, array, subscript, at);
        address = element_address(p, array, subscript);
    } else if (!addressed && local && local->mutable && single_pointer_target(local->type) == element) {
        address = local_value(p, index);
        guard_or_panic(p, address.wire, "nil try_pop destination");
    } else if (!local || !local->mutable || local->type != element)
        cf_die(at, "V: try_pop requires a mutable variable of type '%s'", type_name(element));
    for (unsigned i = 0; i < groups; i++) expect(p, ')', "')' around try_pop destination");
    expect(p, ')', "')' after try_pop destination");
    VJoin received = {.slot = WIRE_NONE};
    VValue status = try_channel_operation(p, channel, (VValue){0}, &received, false, false, at);
    uint32_t done = label(p);
    branch(p, OP_BRNZ, status.wire, done);
    VValue value = join_value(p, received);
    if (address.type) {
        store_field(p, address, &(VField){.type = element}, value);
    } else if (local->array_binding || (local->borrowed_array && array_type(element) && !array_of(element).length)) {
        VValue binding = read_slot(p, element, index);
        if (local->borrowed_array) replace_array_binding(p, binding, value);
        else store_array_binding(p, binding, value, p->array_scope);
    } else if (record_type(element)) {
        copy_record(p, local_value(p, index), value);
    } else if (local->element_ref || local->scalar_offset || underlying(element) == VT_STRING) {
        VValue address = local->scalar_offset ? scalar_local_address(p, local) : read_slot(p, VT_POINTER, index);
        store_field(p, address, &(VField){.type = element}, value);
        if (local->string_size) write_string_size(p, local->string_size, value);
    } else {
        if (local->buffer_slot) write_buffer_storage(p, local->buffer_slot, value);
        write_slot(p, index, value);
    }
    mark(p, done);
    return status;
}

static VValue channel_member(VParser *p, VValue channel, VToken member) {
    if (cf_str_eq(member.text, CF_STR_LIT("str"))) {
        expect(p, '(', "'(' after channel str");
        expect(p, ')', "')' after channel str");
        return interpolated_value(p, channel, member.line);
    }
    if (cf_str_eq(member.text, CF_STR_LIT("cap"))) return load_field(p, channel, &channel_cap);
    bool push = cf_str_eq(member.text, CF_STR_LIT("try_push"));
    if (push || cf_str_eq(member.text, CF_STR_LIT("try_pop"))) {
        expect(p, '(', "'(' after channel method");
        VType element = channel_of(channel.type)->element;
        if (!push) return channel_try_pop(p, channel, element, member.line);
        VValue item = coerce(p, element, typed_expression(p, 1, element), member.line, false);
        expect(p, ')', "')' after try_push argument");
        return try_channel_operation(p, channel, item, NULL, false, false, member.line);
    }
    if (cf_str_eq(member.text, CF_STR_LIT("close"))) {
        expect(p, '(', "'(' after channel close");
        VValue error = kind(p) == ')' ? message_error(p, string_constant(p, "channel closed"), constant(p, VT_INT, 0), member.line)
                                     : coerce(p, VT_ERROR, expression(p, 1), member.line, false);
        expect(p, ')', "')' after channel close");
        lock_word(p, channel);
        store_field(p, channel, &channel_error, error);
        store_field(p, channel, &channel_closed, constant(p, VT_BOOL, 1));
        unlock_word(p, channel);
        return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
    }
    const VField *field = cf_str_eq(member.text, CF_STR_LIT("len")) ? &channel_len :
                          cf_str_eq(member.text, CF_STR_LIT("closed")) ? &channel_closed : NULL;
    if (!field) cf_die(member.line, "V: unknown channel member '%.*s'", CF_STR_FMT(member.text));
    lock_word(p, channel);
    VValue value = load_field(p, channel, field);
    unlock_word(p, channel);
    if (field == &channel_len) {
        VValue zero = constant(p, VT_INT, 0);
        VValue buffered = compare(p, CC_GT, load_field(p, channel, &channel_cap), zero);
        value.wire = emit(p, OP_MUX, FLAG_PURE, 0, value.wire, zero.wire, buffered.wire, 0);
    }
    return value;
}

static VValue sort_array(VParser *p, VValue array, bool with_compare, bool copy, int at);
typedef enum {
    V_ARRAY_OP_NONE, V_ARRAY_OP_FILTER, V_ARRAY_OP_COUNT, V_ARRAY_OP_ANY, V_ARRAY_OP_ALL, V_ARRAY_OP_MAP
} VArrayOperation;

static VArrayOperation array_operation_kind(CfStr name) {
    if (cf_str_eq(name, CF_STR_LIT("filter"))) return V_ARRAY_OP_FILTER;
    if (cf_str_eq(name, CF_STR_LIT("count"))) return V_ARRAY_OP_COUNT;
    if (cf_str_eq(name, CF_STR_LIT("any"))) return V_ARRAY_OP_ANY;
    if (cf_str_eq(name, CF_STR_LIT("all"))) return V_ARRAY_OP_ALL;
    if (cf_str_eq(name, CF_STR_LIT("map"))) return V_ARRAY_OP_MAP;
    return V_ARRAY_OP_NONE;
}

static VValue array_operation(VParser *p, VValue array, VToken member, VArrayOperation mode);
static VValue prepend_array(VParser *p, VValue array, int at);
static VValue array_end(VParser *p, VValue array, VToken method);
static VValue push_array_items(VParser *p, VValue array, int at);
static VValue trim_array(VParser *p, VValue array, int at);
static VValue copy_array_ordered(VParser *p, VValue array, VToken method, bool repeat);
static VValue reverse_in_place(VParser *p, VValue array, int at);
static VValue insert_array_elements(VParser *p, VValue array, int at);
static VValue delete_array_elements(VParser *p, VValue array, VToken method);
static VValue remove_map_entries(VParser *p, VValue map, VToken method, bool clear);
static VValue move_map(VParser *p, VValue map, int at);
static VValue reserve_map_entries(VParser *p, VValue map, int at);
static VValue ensure_array_capacity(VParser *p, VValue array, VToken method);

static bool writable_array(VValue array) {
    return array.writable && (array.array_binding || array.array_slot);
}

static VValue array_method_binding(VParser *p, VValue array, const char *method, int at) {
    VType target = array_pointer_target(array.type);
    if (target) {
        array.type = target;
        guard_or_panic(p, array.wire, "nil array reference");
    }
    if (array_of(array.type).length || (!target && !writable_array(array)))
        cf_die(at, "V: %s requires a mutable dynamic array or a reference to one", method);
    return target ? array : mutable_argument(p, array);
}

static void branch_if_array_unshared(VParser *p, VValue array, VValue flags, uint32_t unshared) {
    uint32_t shared = label(p);
    uint16_t is_slice = op(p, OP_AND, flags.wire, constant(p, array_flags_type, V_ARRAY_IS_SLICE).wire);
    branch(p, OP_BRNZ, is_slice, shared);
    VValue marker = load_field(p, array, &array_slice_marker);
    branch(p, OP_BRZ, marker.wire, unshared);
    branch(p, OP_BRZ, load_field(p, marker, &array_has_slices).wire, unshared);
    mark(p, shared);
}

static void detach_empty_array(VParser *p, VValue array, VValue flags) {
    VValue nil = constant(p, VT_POINTER, 0);
    VValue zero = constant(p, VT_INT, 0);
    uint32_t keep = (uint32_t)~(V_ARRAY_MANAGED | V_ARRAY_NOSCAN_DATA | V_ARRAY_IS_SLICE);
    flags.wire = op(p, OP_AND, flags.wire, constant(p, array_flags_type, keep).wire);
    init_array_capacity(p, array, nil.wire, zero, zero, constant(p, VT_USIZE, 0), flags);
    store_field(p, array, &array_field_writer, nil);
    store_field(p, array, &array_slice_marker, nil);
    store_field(p, array, &array_external_data, constant(p, VT_BOOL, 0));
    store_field(p, array, &array_data_owner, nil);
}

static VValue clear_array(VParser *p, VValue array, int at) {
    array = array_method_binding(p, array, "clear", at);
    expect(p, ')', "')' after clear");
    VValue flags = array_flags(p, array);
    uint32_t finish = label(p);
    branch_if_array_unshared(p, array, flags, finish);
    detach_empty_array(p, array, flags);
    mark(p, finish);
    store_field(p, array, &(VField){.type = VT_INT, .offset = V_ARRAY_LENGTH}, constant(p, VT_INT, 0));
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static VValue free_array(VParser *p, VValue array, int at) {
    if (!p->unsafe) cf_die(at, "V: array.free requires unsafe");
    expect(p, ')', "')' after free");
    VValue result = {.type = VT_VOID, .wire = WIRE_NONE};
    /* A read-only descriptor can share storage with other values. Its
     * allocation owner reclaims the backing when the scope exits. */
    if (array_type(array.type) && !array_of(array.type).length && !writable_array(array))
        return result;
    if (underlying(array.type) == VT_ARRAY_VIEW)
        guard_or_panic(p, array.wire, "nil array reference");
    else
        array = array_method_binding(p, array, "free", at);
    VValue flags = array_flags(p, array);
    VValue retained = constant(p, array_flags_type, V_ARRAY_IS_SLICE | V_ARRAY_NOFREE);
    uint32_t done = label(p);
    branch(p, OP_BRNZ, op(p, OP_AND, flags.wire, retained.wire), done);
    branch(p, OP_BRNZ, load_field(p, array, &array_external_data).wire, done);
    branch(p, OP_BRZ, array_data(p, array), done);
    /* A header may have aliases. The allocation owner still releases its backing. */
    detach_empty_array(p, array, flags);
    mark(p, done);
    return result;
}

static VValue array_flags_member(VParser *p, VValue array) {
    if (kind(p) != '.') return array_flags(p, array);
    VLexer after = p->lex;
    v_advance(&after);
    VToken method = after.token;
    bool has = cf_str_eq(method.text, CF_STR_LIT("has"));
    bool set = cf_str_eq(method.text, CF_STR_LIT("set"));
    bool clear = cf_str_eq(method.text, CF_STR_LIT("clear"));
    if (!has && !set && !clear) return array_flags(p, array);
    p->lex = after;
    v_advance(&p->lex);
    expect(p, '(', "'(' after array flag method");
    VValue bits = coerce(p, array_flags_type, typed_expression(p, 1, array_flags_type), method.line, false);
    expect(p, ')', "')' after array flag");
    if (has) {
        VValue flags = array_flags(p, array);
        flags.wire = op(p, OP_AND, flags.wire, bits.wire);
        return compare(p, CC_EQ, flags, bits);
    }
    if (!writable_array(array))
        cf_die(method.line, "V: changing array flags requires a mutable array");
    array = mutable_argument(p, array);
    VValue flags = array_flags(p, array);
    if (clear) bits.wire = op(p, OP_BITNOT, bits.wire, WIRE_NONE);
    flags.wire = op(p, set ? OP_OR : OP_AND, flags.wire, bits.wire);
    store_array_flags(p, array, flags);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

typedef enum {
    V_FLAG_NONE, V_FLAG_HAS, V_FLAG_ALL, V_FLAG_IS_EMPTY,
    V_FLAG_SET, V_FLAG_CLEAR, V_FLAG_TOGGLE, V_FLAG_SET_ALL, V_FLAG_CLEAR_ALL,
} VFlagMethod;

static VFlagMethod flag_method_kind(CfStr name) {
    static const char *const names[] = {
        [V_FLAG_HAS] = "has", [V_FLAG_ALL] = "all", [V_FLAG_IS_EMPTY] = "is_empty",
        [V_FLAG_SET] = "set", [V_FLAG_CLEAR] = "clear", [V_FLAG_TOGGLE] = "toggle",
        [V_FLAG_SET_ALL] = "set_all", [V_FLAG_CLEAR_ALL] = "clear_all",
    };
    for (VFlagMethod method = V_FLAG_HAS; method <= V_FLAG_CLEAR_ALL; method++)
        if (cf_str_eq(name, cf_str_cstr(names[method]))) return method;
    return V_FLAG_NONE;
}

static VValue flag_method_call(VParser *p, VValue receiver, VType type, VFlagMethod method, VToken name) {
    if (receiver.type != type) receiver = enum_reference_value(p, receiver, type);
    bool takes_mask = method == V_FLAG_HAS || method == V_FLAG_ALL ||
                      method == V_FLAG_SET || method == V_FLAG_CLEAR || method == V_FLAG_TOGGLE;
    VValue bits = {0};
    if (takes_mask) {
        bits = typed_expression(p, 1, type);
        VType target = scalar_pointer_target(bits.type);
        if (enum_type(target)) bits = enum_reference_value(p, bits, target);
        bits = coerce(p, type, bits, name.line, false);
    }
    expect(p, ')', "')' after flag enum method arguments");
    if (method == V_FLAG_IS_EMPTY) return compare(p, CC_EQ, receiver, constant(p, type, 0));
    if (method == V_FLAG_HAS || method == V_FLAG_ALL) {
        VValue intersection = {.type = type, .wire = op(p, OP_AND, receiver.wire, bits.wire)};
        if (method == V_FLAG_ALL) return compare(p, CC_EQ, intersection, bits);
        return compare(p, CC_NE, intersection, constant(p, type, 0));
    }
    if (!receiver.enum_slot && !receiver.scalar_address)
        cf_die(name.line, "V: %.*s requires a mutable flag enum", CF_STR_FMT(name.text));
    VValue address = {.type = VT_POINTER, .wire = receiver.scalar_address - 1};
    VField storage = {.type = type};
    VValue value;
    if (takes_mask) {
        value = receiver.scalar_address ? load_field(p, address, &storage)
                                      : read_slot(p, type, receiver.enum_slot - 1);
        uint8_t operation = OP_OR;
        if (method == V_FLAG_TOGGLE) operation = OP_XOR;
        if (method == V_FLAG_CLEAR) {
            operation = OP_AND;
            bits.wire = op(p, OP_BITNOT, bits.wire, WIRE_NONE);
        }
        value.wire = op(p, operation, value.wire, bits.wire);
    } else {
        uint64_t mask = method == V_FLAG_SET_ALL ? flag_enum_mask(type) : 0;
        value = constant(p, type, integer_bits(underlying(type), mask).value.integer);
    }
    if (receiver.scalar_address) store_field(p, address, &storage, value);
    else write_slot(p, receiver.enum_slot - 1, value);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static int32_t reflected_type_id(const VField *field) {
    return reflected_index(field->type);
}

static VValue dynamic_type_name(VParser *p, VValue value, int at) {
    uint16_t id = record_helper(value.type, V_RECORD_TYPE_NAME, at);
    return call(p, OP_CORE_CALL, id, VT_STRING, &value, 1, 1);
}

static VValue interface_type_id(VParser *p, VValue value) {
    VValue tag = load_field(p, value, &sum_tag_field);
    uint16_t result = typed_slot(p, VT_INT);
    uint32_t done = label(p);
    for (VType type = 1; type <= VT_RUNE; type++) {
        if (reflected_index(type) == (int32_t)type) continue;
        write_slot(p, result, constant(p, VT_INT, reflected_index(type)));
        branch(p, OP_BRNZ, compare(p, CC_EQ, tag, constant(p, VT_INT, type)).wire, done);
    }
    write_slot(p, result, tag);
    mark(p, done);
    return read_slot(p, VT_INT, result);
}

static VValue sum_type_id(VParser *p, VValue value) {
    const VRecord *sum = record_of(value.type);
    VValue tag = load_field(p, value, &sum_tag_field);
    uint16_t result = typed_slot(p, VT_INT);
    uint32_t done = label(p);
    for (uint32_t i = 0; i < sum->field_count; i++) {
        write_slot(p, result, constant(p, VT_INT, reflected_type_id(&sum->fields[i])));
        if (i + 1 < sum->field_count)
            branch(p, OP_BRNZ, compare(p, CC_EQ, tag, constant(p, VT_INT, i)).wire, done);
    }
    mark(p, done);
    return read_slot(p, VT_INT, result);
}

static bool discard_fallback_value(const VParser *p) {
    return p->depth == p->discard_expression_depth && kind(p) == '{' && terminal_fallback(p->lex);
}

static VValue bounds_fallback(VParser *p, VValue value, uint32_t missing, int at, const char *failure) {
    bool discard = discard_fallback_value(p);
    VJoin join = fallback_join(p, value.type, discard);
    if (!discard) store_join_value(p, &join, value, at);
    uint32_t done = label(p);
    jump(p, done);
    mark(p, missing);
    int locals = p->local;
    bind_error(p, message_error(p, string_constant(p, failure), constant(p, VT_INT, 0), at));
    block(p, &join);
    p->local = locals;
    mark(p, done);
    return discard ? (VValue){.type = VT_VOID, .wire = WIRE_NONE} : join_value(p, join);
}

static VField mutable_field(VParser *p, VValue *base, VToken member, const VField *reflected);

/* Only inline fields belong to an aggregate. Array and map storage is
 * managed by its allocation scope, and pointer fields can be borrowed. */
static void release_record_fields(VParser *p, VValue value, VToken name) {
    const VRecord *record = record_of(value.type);
    if (record->is_union || record->is_interface || record->is_map) return;
    enter(p);
    for (uint32_t i = 0; i < record->field_count; i++) {
        const VField *field = &record->fields[i];
        if (field->shared || (underlying(field->type) != VT_STRING && !record_type(field->type))) continue;
        uint32_t skip = 0;
        if (record->is_option || record->is_sum) {
            skip = label(p);
            VValue tag = load_field(p, value, &sum_tag_field);
            VValue active = constant(p, VT_INT, record->is_option ? 1 : i);
            branch(p, OP_BRZ, compare(p, CC_EQ, tag, active).wire, skip);
        }
        VValue item = load_field(p, value, field);
        if (underlying(item.type) == VT_STRING) {
            release_string(p, item, name.line);
        } else {
            int method = find_method(p, item, name, false);
            if (method < 0) release_record_fields(p, item, name);
            else if (functions[method].param_count == 1) invoke_function(p, method, &item, name.line);
        }
        if (record->is_option || record->is_sum) mark(p, skip);
    }
    p->depth--;
}

static VValue postfix(VParser *p, VValue value, uint32_t first_operand, bool receiving) {
    while (kind(p) == '.' || kind(p) == '[' || (kind(p) == '#' && peek(p) == '[') ||
           kind(p) == '(' || kind(p) == V_AS ||
           (!receiving && kind(p) == V_OR_BLOCK) || (kind(p) == '?' && option_type(value.type)) ||
           (kind(p) == '!' && result_type(value.type))) {
        if (token(p).text.ptr == p->assignment_selector) return value;
        if (word_token(token(p)) && peek(p) == ':') break;
        /* A shorthand enum key or element can follow a value without a comma. */
        if (kind(p) == '.' && (p->lex.newline_before ||
            (enum_type(value.type) && isspace((unsigned char)token(p).text.ptr[-1])))) {
            VLexer next = p->lex;
            v_advance(&next);
            VToken member = next.token;
            v_advance(&next);
            if (next.token.kind == ':' || (enum_type(value.type) && next.token.kind != '(' &&
                lookup_enum_member(value.type, member.text))) break;
        }
        /* A new line starts an array expression, as does an empty pair of brackets. */
        if (kind(p) == '[' && (p->lex.newline_before || peek(p) == ']')) break;
        if (kind(p) == '(' && enum_type(value.type)) break;
        if (kind(p) == '(' && !callback_type(value.type) &&
            (p->lex.newline_before || parenthesized_index_update(p, false))) break;
        int at = line(p);
        bool fallback = take(p, V_OR_BLOCK);
        if (fallback || take(p, '!') || take(p, '?')) {
            bool discard = fallback && discard_fallback_value(p);
            value = option_type(value.type) ? checked_option(p, value, at, fallback, discard)
                                            : checked_result(p, value, at, fallback, discard);
            continue;
        }
        if (kind(p) == '[' && callback_type(value.type) && type_application_followed_by(p->lex, '(')) {
            /* Generic aliases retain their own bindings. Inline callback
             * parameters and closures are specialized with the enclosing body. */
            uint16_t binding = alias_type(value.type) ? alias_of(value.type)->bindings : p->bindings;
            if (!binding) cf_die(at, "V: callback has no type parameters");
            VTypeBindings given = {.params = type_bindings.data[binding - 1].params};
            parse_type_arguments(p, &given, 0);
            if (memcmp(given.types, type_bindings.data[binding - 1].types,
                       given.params.count * sizeof(*given.types)))
                cf_die(at, "V: type arguments do not match callback '%s'", type_name(value.type));
        }
        if (take(p, '(')) {
            value = parse_callback_args(p, value, at);
            continue;
        }
        bool gated = take(p, '#');
        if (take(p, '[')) {
            value = narrow_variant_value(p, narrow_option_member(p, value), at);
            value = indexed_value(p, value, gated, at);
            continue;
        }
        if (kind(p) == V_AS) {
            VToken cast = expect(p, V_AS, "'as'");
            value = variant_cast(p, value, cast, false);
            continue;
        }
        v_advance(&p->lex);
        const VField *reflected = NULL;
        VToken member = reflected_method_selector(p, token(p));
        bool reflected_call = member.kind != 0;
        if (reflected_call) v_advance(&p->lex);
        else member = field_selector(p, "a member name", &reflected);
        value = narrow_option_member(p, value);
        value = narrow_variant_value(p, value, member.line);
        while (pointer_type(value.type) && !alias_type(value.type)) {
            VType inner = pointer_types.data[underlying(value.type) - VT_POINTER_BASE].pointee;
            if (!pointer_type(inner)) break;
            guard_or_panic(p, value.wire, "nil receiver reference");
            value = load_field(p, value, &(VField){.type = inner});
        }
        if (kind(p) == '(') {
            if (alias_type(value.type) && (pointer_type(value.type) || underlying(value.type) == VT_STRING)) {
                int direct = find_method(p, value, member, false);
                if (direct >= 0) {
                    v_advance(&p->lex);
                    value = parse_function_call(p, direct, &value, reflected_call);
                    continue;
                }
            }
        }
        if (value.reference_result && kind(p) == '=' && p->depth == p->discard_expression_depth) {
            VField field = mutable_field(p, &value, member, reflected);
            v_advance(&p->lex);
            VValue item = coerce(p, field.type, typed_expression(p, 1, field.type), member.line, false);
            if (field.array_binding) {
                VValue binding = record_at(p, value, field.type, field.offset);
                replace_array_binding(p, binding, item);
            } else {
                if (borrows_array(field.type))
                    item = transfer_array_value(p, item, application_allocations(p, member.line));
                store_field(p, value, &field, item);
            }
            return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
        }
        VType receiver_type = value.type;
        VType target = accessible_pointer_target(p, value.type, member.line);
        if (underlying(target) == VT_STRING) {
            value = read_string_reference(p, value, target);
        } else if (array_type(target) && !type_application_followed_by(p->lex, '(') &&
                   (kind(p) != '(' || cf_str_eq(member.text, CF_STR_LIT("join")) ||
                    cf_str_eq(member.text, CF_STR_LIT("wait")) || cf_str_eq(member.text, CF_STR_LIT("map")) ||
                    cf_str_eq(member.text, CF_STR_LIT("any")) || cf_str_eq(member.text, CF_STR_LIT("all")) ||
                    cf_str_eq(member.text, CF_STR_LIT("count")))) {
            guard_or_panic(p, value.wire, "nil array reference");
            value.type = target;
        } else if (map_type(target)) {
            value = read_map_reference(p, value, target);
        } else if (record_type(target)) {
            if (interface_type(target) || sum_type(target)) {
                uint16_t valid = compare(p, CC_NE, value, constant(p, VT_POINTER, 0)).wire;
                guard_or_panic(p, valid, sum_type(target) ? "cannot dereference a nil sum reference"
                                                         : "cannot dereference a nil interface reference");
            }
            value.type = target;
            layout_record(p, record_of(target));
        }
        if (underlying(value.type) == VT_STRING && cf_str_eq(member.text, CF_STR_LIT("str"))) {
            if (take(p, '(')) {
                expect(p, ')', "')' after str");
                if (alias_type(value.type)) value = interpolated_value(p, value, member.line);
                value.type = VT_STRING;
                continue;
            }
            value.type = typed_pointer_tag(VT_BYTE, 1, member.line);
            value.string_binding = 0;
            value.string_size = 0;
            value.string_address = 0;
            value.writable = false;
            continue;
        }
        if (channel_type(value.type) && !(alias_type(value.type) && kind(p) == '(' &&
            find_method(p, value, member, false) >= 0)) {
            value = channel_member(p, value, member);
            continue;
        }
        int method = -1;
        if (kind(p) == '[' && (type_application_followed_by(p->lex, '(') ||
            (record_type(value.type) && !select_field(record_of(value.type), member, &(VField){0})))) {
            /* An alias can override the method at any level. Keep the
             * explicit arguments until we find its declaring receiver. */
            for (VType receiver = value.type; ; receiver = alias_of(receiver)->aliased) {
                int module = method_module(receiver);
                if (module >= 0) method = specialize_function(p, (uint16_t)module, member, receiver, true);
                if (method >= 0 || !alias_type(receiver)) break;
            }
            if (method < 0 && record_type(value.type)) {
                VEmbeddedMethod promoted = embedded_method(p, value.type, member, true);
                if (promoted.ambiguous)
                    cf_die(member.line, "V: ambiguous embedded method '%.*s'", CF_STR_FMT(member.text));
                if (promoted.function >= 0) {
                    value = embedded_method_receiver(p, value, promoted, member.line);
                    method = specialize_function(p, method_module(value.type), member, value.type, true);
                }
            }
        }
        if (take(p, '(')) {
            VType dynamic = single_pointer_target(value.type);
            if (!dynamic) dynamic = value.type;
            if ((sum_type(dynamic) || interface_type(dynamic)) &&
                (cf_str_eq(member.text, CF_STR_LIT("type_name")) || cf_str_eq(member.text, CF_STR_LIT("type_idx")))) {
                value.type = dynamic;
                if (cf_str_eq(member.text, CF_STR_LIT("type_name"))) {
                    expect(p, ')', "')' after type_name");
                    value = dynamic_type_name(p, value, at);
                    continue;
                }
                expect(p, ')', "')' after type_idx");
                value = interface_type(dynamic) ? interface_type_id(p, value) : sum_type_id(p, value);
                continue;
            }
            if (thread_type(value.type) && cf_str_eq(member.text, CF_STR_LIT("str"))) {
                expect(p, ')', "')' after str");
                VType result = thread_result(value.type);
                value = result ? format_string(p, "thread(%s)", (VValue[4]){[3] = type_name_value(p, result, at)}, 4, at)
                               : string_constant(p, "thread");
                continue;
            }
            if (cf_str_eq(member.text, CF_STR_LIT("wait")) && (thread_type(value.type) ||
                (array_type(value.type) && thread_type(array_of(value.type).element)))) {
                expect(p, ')', "')' after wait");
                value = wait_threads(p, value);
                continue;
            }
            VType flag_type = flag_enum_type(value.type) ? value.type : target;
            VFlagMethod flag_method = flag_enum_type(flag_type) ? flag_method_kind(member.text) : V_FLAG_NONE;
            if (method < 0 && flag_method) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = flag_method_call(p, value, flag_type, flag_method, member);
                    continue;
                }
            }
            int entry = interface_type(value.type) ? field_index(record_of(value.type), member.text) : -1;
            if (entry >= 0 && !record_of(value.type)->fields[entry].interface_field) {
                VValue result = parse_interface_method(p, value, member);
                value = boxed_method_text(p, value, member, result);
                continue;
            }
            if (method < 0 && byte_pointer(value.type) && cf_str_eq(member.text, CF_STR_LIT("free"))) {
                value = free_raw_bytes(p, member.line, &value);
                continue;
            }
            if (method < 0 && (byte_pointer(value.type) || underlying(value.type) == VT_C_STRING) &&
                (cf_str_eq(member.text, CF_STR_LIT("vstring")) || cf_str_eq(member.text, CF_STR_LIT("vstring_with_len")) ||
                 cf_str_eq(member.text, CF_STR_LIT("vstring_literal")) || cf_str_eq(member.text, CF_STR_LIT("vstring_literal_with_len")))) {
                value = vstring_from_pointer(p, value, member);
                continue;
            }
            if (method < 0 && (byte_pointer(value.type) || underlying(value.type) == VT_POINTER) &&
                cf_str_eq(member.text, CF_STR_LIT("vbytes"))) {
                value = vbytes(p, value, member.line);
                continue;
            }
            if (method < 0 && underlying(value.type) == VT_BYTE) {
                VValue result = byte_method(p, value, member);
                if (result.type) {
                    value = result;
                    continue;
                }
            }
            if (method < 0 && underlying(value.type) == VT_STRING) {
                if (cf_str_eq(member.text, CF_STR_LIT("free"))) {
                    method = find_method(p, value, member, false);
                    if (method < 0) {
                        if (!p->unsafe) cf_die(member.line, "V: string.free requires unsafe");
                        expect(p, ')', "')' after free");
                        value = release_string(p, value, member.line);
                        continue;
                    }
                }
                if (cf_str_eq(member.text, CF_STR_LIT("clone"))) {
                    method = find_method(p, value, member, false);
                    if (method < 0) {
                        expect(p, ')', "')' after clone");
                        value = clone_string(p, value, member.line);
                        continue;
                    }
                }
                VStringSearch search = string_search_method(member.text);
                if (search != V_STRING_NO_SEARCH) {
                    value = search_string(p, value, search, member.line);
                    continue;
                }
                VStringTrim trim = string_trim_method(member.text);
                if (trim != V_TRIM_NONE) {
                    value = trim_string(p, value, trim, member.line);
                    continue;
                }
                if (cf_str_eq(member.text, CF_STR_LIT("split"))) {
                    value = split_string(p, value, member.line);
                    continue;
                }
                bool once = cf_str_eq(member.text, CF_STR_LIT("replace_once"));
                if (once || cf_str_eq(member.text, CF_STR_LIT("replace"))) {
                    value = replace_string(p, value, once, member.line);
                    continue;
                }
                if (cf_str_eq(member.text, CF_STR_LIT("runes"))) {
                    value = string_runes(p, value, member.line);
                    continue;
                }
            }
            if (method < 0 && int128_type(value.type)) {
                bool full = cf_str_eq(member.text, CF_STR_LIT("hex_full"));
                bool binary = cf_str_eq(member.text, CF_STR_LIT("bin"));
                bool custom = cf_str_eq(member.text, CF_STR_LIT("str_base"));
                if (full || binary || custom || cf_str_eq(member.text, CF_STR_LIT("hex"))) {
                    VInterpolationFormat spec = {.conversion = binary ? 'b' : 'x'};
                    if (full) spec.modifiers = CF_STR_LIT("032");
                    VValue base = custom ? coerce(p, VT_INT, expression(p, 1), member.line, false)
                                         : constant(p, VT_USIZE, binary ? 2 : 16);
                    expect(p, ')', "')' after integer base conversion");
                    if (custom) {
                        uint16_t valid = word_compare(p, CC_LO, op(p, OP_SUB, base.wire, word_constant(p, 2)), word_constant(p, 35));
                        guard_or_panic(p, valid, "invalid integer base");
                    }
                    value = int128_digits(p, value, base, spec, member.line);
                    continue;
                }
                if (cf_str_eq(member.text, CF_STR_LIT("char_str"))) {
                    expect(p, ')', "')' after char_str");
                    value = display_rune(p, coerce(p, VT_RUNE, value, member.line, true));
                    continue;
                }
            }
            if (method < 0 && (int128_type(value.type) || displayable_aggregate(value.type) || callback_type(value.type) ||
                               enum_type(value.type) || c_pointer(value.type)) &&
                cf_str_eq(member.text, CF_STR_LIT("str"))) {
                method = find_method(p, value, member, false);
                if (method < 0 || (record_type(target) && !functions[method].borrow_receiver &&
                                   !parameter_bit(functions[method].mutable_params, 0) && kind(p) == ')')) {
                    expect(p, ')', "')' after str");
                    if (record_type(target) && !interface_type(target) && !sum_type(target) &&
                        !map_type(target) && !option_type(target)) value.type = receiver_type;
                    VValue custom = scalar_reference_str(p, value, false, member.line);
                    if (custom.type) value = custom;
                    else if (underlying(value.type) == VT_POINTER) {
                        value.type = VT_USIZE;
                        value = format_string(p, "0x%" PRIx64, (VValue[4]){[3] = value}, 4, member.line);
                    } else {
                        value = interpolated_value(p, value, member.line);
                    }
                    continue;
                }
            }
            bool sorted_compare = cf_str_eq(member.text, CF_STR_LIT("sorted_with_compare"));
            bool sort_compare = sorted_compare || cf_str_eq(member.text, CF_STR_LIT("sort_with_compare"));
            bool sorted = sorted_compare || cf_str_eq(member.text, CF_STR_LIT("sorted"));
            if (method < 0 && array_type(value.type) &&
                (sorted || sort_compare || cf_str_eq(member.text, CF_STR_LIT("sort")))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = sort_array(p, value, sort_compare, sorted, member.line);
                    continue;
                }
            }
            if (method < 0 && array_type(value.type) &&
                cf_str_eq(member.text, CF_STR_LIT("equals"))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    VValue other = typed_expression(p, 1, value.type);
                    expect(p, ')', "')' after equals");
                    value = array_equality(p, value, other, member.line);
                    continue;
                }
            }
            if (method < 0 && array_type(value.type) &&
                (cf_str_eq(member.text, CF_STR_LIT("contains")) || cf_str_eq(member.text, CF_STR_LIT("index")) ||
                 cf_str_eq(member.text, CF_STR_LIT("last_index")))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = array_search_method(p, value, member);
                    continue;
                }
            }
            if (method < 0 && array_type(value.type) && cf_str_eq(member.text, CF_STR_LIT("get"))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    VValue index = subscript_expression(p, member.line);
                    expect(p, ')', "')' after array index");
                    value = optional_index(p, value, index, member.line);
                    continue;
                }
            }
            VArrayOperation operation = array_type(value.type) ? array_operation_kind(member.text) : V_ARRAY_OP_NONE;
            if (method < 0 && operation) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = array_operation(p, value, member, operation);
                    continue;
                }
            }
            if (method < 0 && array_type(value.type) && cf_str_eq(member.text, CF_STR_LIT("push_many"))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = push_array_items(p, value, member.line);
                    continue;
                }
            }
            bool insert = cf_str_eq(member.text, CF_STR_LIT("insert"));
            if (method < 0 && (array_type(value.type) || array_pointer_target(value.type)) &&
                (insert || cf_str_eq(member.text, CF_STR_LIT("prepend")))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = insert ? insert_array_elements(p, value, member.line) : prepend_array(p, value, member.line);
                    continue;
                }
            }
            if (method < 0 && (array_type(value.type) || array_pointer_target(value.type)) &&
                (cf_str_eq(member.text, CF_STR_LIT("drop")) || cf_str_eq(member.text, CF_STR_LIT("pop_left")) ||
                 cf_str_eq(member.text, CF_STR_LIT("delete_last")) ||
                 cf_str_eq(member.text, CF_STR_LIT("pop")) || cf_str_eq(member.text, CF_STR_LIT("first")) ||
                 cf_str_eq(member.text, CF_STR_LIT("last")))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = array_end(p, value, member);
                    continue;
                }
            }
            bool grow = cf_str_eq(member.text, CF_STR_LIT("grow_cap")) ||
                        cf_str_eq(member.text, CF_STR_LIT("grow_len"));
            bool reserve = grow || cf_str_eq(member.text, CF_STR_LIT("ensure_cap"));
            bool array_free = cf_str_eq(member.text, CF_STR_LIT("free"));
            if (method < 0 && array_free && underlying(target) == VT_ARRAY_VIEW) {
                value = free_array(p, value, member.line);
                continue;
            }
            if (method < 0 && (reserve || array_free) && (array_type(value.type) || array_pointer_target(value.type))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = reserve ? ensure_array_capacity(p, value, member) : free_array(p, value, member.line);
                    continue;
                }
            }
            bool clear = cf_str_eq(member.text, CF_STR_LIT("clear"));
            bool reserve_map = cf_str_eq(member.text, CF_STR_LIT("reserve"));
            if (method < 0 && map_type(value.type) && cf_str_eq(member.text, CF_STR_LIT("move"))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    expect(p, ')', "')' after move");
                    value = move_map(p, value, member.line);
                    continue;
                }
            }
            if (method < 0 && map_type(value.type) &&
                (reserve_map || clear || cf_str_eq(member.text, CF_STR_LIT("delete")))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = reserve_map ? reserve_map_entries(p, value, member.line)
                                        : remove_map_entries(p, value, member, clear);
                    continue;
                }
            }
            if (method < 0 && (array_type(value.type) || array_pointer_target(value.type)) &&
                (cf_str_eq(member.text, CF_STR_LIT("delete")) || cf_str_eq(member.text, CF_STR_LIT("delete_many")))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = delete_array_elements(p, value, member);
                    continue;
                }
            }
            if (method < 0 && (array_type(value.type) || array_pointer_target(value.type)) &&
                (clear || cf_str_eq(member.text, CF_STR_LIT("trim")))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = clear ? clear_array(p, value, member.line) : trim_array(p, value, member.line);
                    continue;
                }
            }
            if (method < 0 && array_type(value.type) && underlying(array_of(value.type).element) == VT_STRING &&
                cf_str_eq(member.text, CF_STR_LIT("join"))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = join_strings(p, value, member.line);
                    continue;
                }
            }
            if (method < 0 && array_type(value.type) && array_of(value.type).element == VT_RUNE &&
                cf_str_eq(member.text, CF_STR_LIT("string"))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = runes_string(p, value, member.line);
                    continue;
                }
            }
            if (method < 0 && (array_type(value.type) || map_type(value.type)) &&
                cf_str_eq(member.text, CF_STR_LIT("clone"))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    expect(p, ')', "')' after clone");
                    value = copy_array_value(p, value, p->array_scope, V_RECORD_CLONE);
                    p->array_scope_used = true;
                    value.writable = true;
                    continue;
                }
            }
            if (method < 0 && (array_type(value.type) || array_pointer_target(value.type)) &&
                cf_str_eq(member.text, CF_STR_LIT("reverse_in_place"))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = reverse_in_place(p, value, member.line);
                    continue;
                }
            }
            bool repeat = cf_str_eq(member.text, CF_STR_LIT("repeat"));
            if (method < 0 && array_type(value.type) &&
                (cf_str_eq(member.text, CF_STR_LIT("reverse")) || (repeat && !array_of(value.type).length))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = copy_array_ordered(p, value, member, repeat);
                    continue;
                }
            }
            bool map_values = cf_str_eq(member.text, CF_STR_LIT("values"));
            if (method < 0 && map_type(value.type) &&
                (map_values || cf_str_eq(member.text, CF_STR_LIT("keys")))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    expect(p, ')', "')' after map method arguments");
                    VValue entries = load_field(p, value, &record_of(value.type)->fields[map_values]);
                    value = copy_array_value(p, entries, p->array_scope, V_RECORD_CLONE);
                    p->array_scope_used = true;
                    value.writable = true;
                    continue;
                }
            }
            if (array_type(value.type) && underlying(array_of(value.type).element) == VT_BYTE &&
                cf_str_eq(member.text, CF_STR_LIT("bytestr"))) {
                value = bytestr(p, value, member.line);
                continue;
            }
            bool message = cf_str_eq(member.text, CF_STR_LIT("msg"));
            bool error_code = cf_str_eq(member.text, CF_STR_LIT("code"));
            if (underlying(value.type) == VT_ERROR && cf_str_eq(member.text, CF_STR_LIT("str"))) {
                expect(p, ')', "')' after error method");
                value = error_string(p, value, member.line);
                continue;
            }
            if (underlying(value.type) == VT_ERROR && (message || error_code)) {
                expect(p, ')', "')' after error method");
                value = error_value(p, value, message);
                continue;
            }
            if (method < 0 && (message || error_code) &&
                embeds_error(value.type) &&
                find_function(p, record_of(value.type)->module, member.text, value.type) < 0) {
                expect(p, ')', "')' after Error method");
                value = message ? string_constant(p, "") : constant(p, VT_INT, 0);
                continue;
            }
            if (method < 0 && record_type(value.type)) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    VField field;
                    const VRecord *owner = select_field(record_of(value.type), member, &field);
                    if (owner && (callback_type(field.type) || callback_type(single_pointer_target(field.type)) ||
                                  (option_type(field.type) && callback_type(record_of(field.type)->fields[0].type)))) {
                        check_reflected_field_access(p, owner, &field, reflected, member.line);
                        VValue callable = narrow_option_member(p, read_selected_field(p, value, field));
                        if (option_type(callable.type)) cf_die(member.line, "V: unwrap an optional callback before calling it");
                        if (!callback_type(callable.type)) {
                            guard_or_panic(p, callable.wire, "cannot call a nil function reference");
                            callable = load_field(p, callable, &(VField){.type = single_pointer_target(field.type)});
                        }
                        value = parse_callback_args(p, callable, member.line);
                        continue;
                    }
                    bool uniform = true;
                    if (sum_type(value.type) &&
                        common_sum_field(record_of(value.type), member, &field, &uniform, 0) &&
                        callback_type(field.type)) {
                        value = parse_callback_args(p, sum_field_value(p, value, member, field, uniform), member.line);
                        continue;
                    }
                    VEmbeddedMethod promoted = find_embedded_method(p, value.type, member);
                    if (promoted.ambiguous)
                        cf_die(member.line, "V: ambiguous embedded method '%.*s'", CF_STR_FMT(member.text));
                    if (promoted.function >= 0) {
                        method = promoted.function;
                        value = embedded_method_receiver(p, value, promoted, member.line);
                    }
                }
            }
            if (method < 0) method = find_method(p, value, member, false);
            if (method < 0 && vlib_scalar_receiver(underlying(value.type))) {
                method = register_vlib_function(p, underlying(value.type), member);
                if (method >= 0) value.type = functions[method].receiver;
            }
            if (method < 0 && array_free && (record_type(value.type) || underlying(value.type) == VT_ERROR)) {
                if (!p->unsafe) cf_die(member.line, "V: free requires unsafe");
                expect(p, ')', "')' after free");
                if (underlying(value.type) == VT_ERROR) {
                    uint32_t done = label(p);
                    branch(p, OP_BRZ, value.wire, done);
                    release_string(p, load_field(p, value, &error_message_field), member.line);
                    mark(p, done);
                } else {
                    release_record_fields(p, value, member);
                }
                value = (VValue){.type = VT_VOID, .wire = WIRE_NONE};
                continue;
            }
            if (method < 0) method = find_method(p, value, member, true);
            /* V also permits a reflected call to a mutable method on a value receiver. */
            if (record_type(target) || reflected_call) value.writable = true;
            if (record_type(target) && functions[method].releases_receiver) value.record_reference = true;
            VValue result = parse_function_call(p, method, &value, reflected_call);
            value = boxed_method_text(p, value, member, result);
            if (reflected_call && !option_type(value.type) && !result_type(value.type) && take(p, V_OR_BLOCK))
                skip_block(&p->lex);
            if (functions[method].inactive) g_cf.node_count = first_operand;
        } else if (array_type(value.type) && cf_str_eq(member.text, CF_STR_LIT("flags"))) {
            value = array_flags_member(p, value);
        } else if (array_type(value.type) && cf_str_eq(member.text, CF_STR_LIT("element_size"))) {
            value = constant(p, VT_INT, element_stride(array_of(value.type).element));
        } else if (array_type(value.type) && cf_str_eq(member.text, CF_STR_LIT("cap"))) {
            value = array_capacity(p, value);
        } else if (array_type(value.type) && cf_str_eq(member.text, CF_STR_LIT("data"))) {
            VValue data = {.type = VT_POINTER, .wire = array_data(p, value)};
            if (underlying(array_of(value.type).element) == VT_BYTE)
                data.buffer_capacity = array_capacity(p, value).wire + 1;
            value = data;
        } else if ((array_type(value.type) || underlying(value.type) == VT_ARRAY_VIEW) &&
                   cf_str_eq(member.text, CF_STR_LIT("offset"))) {
            value = load_field(p, value, &array_offset_field);
            guard_or_panic(p, compare(p, CC_LE, value, constant(p, VT_USIZE, INT32_MAX)).wire,
                           "array offset does not fit int");
            value.type = VT_INT;
        } else if (map_type(value.type) && cf_str_eq(member.text, CF_STR_LIT("len"))) {
            value = collection_length(p, value, member.line);
        } else if (sum_type(value.type)) {
            VField field;
            bool uniform = true;
            const VRecord *sum = record_of(value.type);
            if (!common_sum_field(sum, member, &field, &uniform, 0))
                cf_die(member.line, "V: '%.*s' is not a common field of '%s'", CF_STR_FMT(member.text), sum->name);
            value = sum_field_value(p, value, member, field, uniform);
            if (underlying(value.type) == VT_STRING) value.string_binding = V_STRING_MEMBER;
        } else if (record_type(value.type)) {
            const VRecord *record = record_of(value.type);
            VField field;
            const VRecord *owner = select_field(record, member, &field);
            int slot = !owner && record->is_interface ? field_index(record, member.text) : -1;
            if (slot >= 0) {
                field = record->fields[slot];
                if (field.mutable && !value.writable && !record_type(target))
                    cf_die(member.line, "V: method requires a mutable receiver");
                if (field.unsafe_call) cf_die(member.line, "V: cannot bind an unsafe interface method");
                VValue code = interface_method_code(p, value, &field);
                VValue data = interface_receiver(p, value, &field);
                value = bind_method(p, data, code, member.line);
                continue;
            }
            if (!owner) {
                if (record_type(target)) value.writable = true;
                VValue bound = method_value(p, value, member, method, record_type(target));
                if (!bound.type)
                    cf_die(member.line, "V: unknown field '%.*s' of '%s'", CF_STR_FMT(member.text), record->name);
                value = bound;
                continue;
            }
            check_reflected_field_access(p, owner, &field, reflected, member.line);
            if (owner->is_union && !p->unsafe) {
                v_warning(p, member.line, "reading a union field requires unsafe");
            }
            value = read_selected_field(p, value, field);
            if (kind(p) == V_AS && option_type(value.type)) {
                VToken cast = expect(p, V_AS, "'as'");
                value = variant_cast(p, value, cast, true);
            }
            value.reflected_option = reflected && option_type(value.type);
            if (underlying(value.type) == VT_STRING) value.string_binding = V_STRING_MEMBER;
        } else if (vlib_scalar_receiver(underlying(value.type)) && !cf_str_eq(member.text, CF_STR_LIT("len"))) {
            value = method_value(p, value, member, method, false);
            if (!value.type) cf_die(member.line, "V: unsupported member");
        } else {
            if (!cf_str_eq(member.text, CF_STR_LIT("len"))) cf_die(member.line, "V: unsupported member");
            value = collection_length(p, value, member.line);
        }
    }
    if (kind(p) == V_IS || kind(p) == V_NOT_IS) return value;
    if (kind(p) == '{' && p->depth == p->match_subject_depth) return value;
    VType expected = expected_expression_type(p);
    if (value.type == expected && interface_type(value.type)) return value;
    /* A reference to a sum borrows its tag and payload together, even
     * when a type guard permits field access through the active variant. */
    VType sum = single_pointer_target(value.type);
    if (sum_type(sum) && (expected == VT_POINTER || expected == value.type || expected == sum)) return value;
    if (sum_type(value.type) && ends_expression(kind(p)) &&
        (expected == value.type || single_pointer_target(expected) == value.type))
        return value;
    /* A mutable loop binding prints the alias stored in the collection.
     * A direct pointer binding instead prints its narrowed payload. */
    if (value.iteration_ref && p->depth == p->display_depth && kind(p) == ')' &&
        alias_type(single_pointer_target(value.type)) && sum_type(single_pointer_target(value.type)) &&
        find_narrowing(p->narrowing, value.wire, true))
        return variant_receiver(p, value);
    /* A shared sum alias is formatted from its locked storage. A custom
     * str method also needs the full sum, even under a variant guard. */
    if (p->depth == p->display_depth && alias_type(value.type) && sum_type(value.type) &&
        (kind(p) == '}' || kind(p) == ':' || kind(p) == ')')) {
        VToken name = {.text = CF_STR_LIT("str"), .kind = V_NAME, .line = line(p)};
        if (value.shared || find_method(p, value, name, false) >= 0) return value;
    }
    return narrow_variant_value(p, value, line(p));
}

static bool reference_type_followed_by(const VParser *p, int end) {
    VLexer after = p->lex;
    if (after.token.kind != V_NAME || find_local(p, after.token.text) >= 0) return false;
    v_advance(&after);
    if (after.token.kind == '.') {
        v_advance(&after);
        if (after.token.kind != V_NAME) return false;
        v_advance(&after);
    }
    return after.token.kind == end || type_application_followed_by(after, end);
}

static VValue new_array_reference(VParser *p, VType type, int at) {
    if (!has_runtime()) cf_die(at, "V: array references require a V application or test entry point");
    VValue value = type ? sized_array_literal(p, type) : array_literal(p, VT_VOID);
    type = value.type;
    VValue storage = transfer_array(p, value, application_allocations(p, at), V_RECORD_CLONE, true);
    storage.type = typed_pointer_tag(type, 1, at);
    return storage;
}

static VValue new_literal_reference(VParser *p, VType type, int at) {
    if (array_type(type)) return new_array_reference(p, type, at);
    if (type && !record_type(type)) cf_die(at, "V: a reference literal requires a struct, array, or map");
    VValue value = type ? named_initializer(p, type, at) : map_literal(p, VT_VOID);
    type = value.type;
    VValue storage = retain_record_storage(p, value, at);
    storage.type = typed_pointer_tag(type, 1, at);
    return storage;
}

static bool c_record_layout_matches(const VRecord *source, const VRecord *target) {
    if (source->size != target->size || source->alignment < target->alignment ||
        source->field_count != target->field_count) return false;
    for (uint32_t i = 0; i < target->field_count; i++) {
        const VField *expected = &target->fields[i];
        int index = field_index(source, expected->name);
        if (index < 0) return false;
        const VField *actual = &source->fields[index];
        if (actual->offset != expected->offset || actual->inline_array != expected->inline_array) return false;
        VType a = underlying(actual->type), b = underlying(expected->type);
        if (actual->inline_array) {
            VArrayType left = array_of(a), right = array_of(b);
            if (left.length != right.length) return false;
            a = underlying(left.element);
            b = underlying(right.element);
        }
        if (a != b && (!integer_width(a) || integer_width(a) != integer_width(b))) return false;
    }
    return true;
}

static VValue cast_reference(VParser *p, unsigned depth, int at) {
    VType reference = parse_pointer_target(p, depth);
    VType target = single_pointer_target(reference);
    expect(p, '(', "'(' after reference type");
    VValue value = cast_operand(p, reference);
    expect(p, ')', "')' after reference operand");
    if (alias_type(target) && underlying(target) == VT_STRING && underlying(value.type) == VT_STRING)
        return allocate_string_reference(p, value, reference, at);
    if (p->unsafe && comptime_struct_type(target)) {
        value = narrow_option_member(p, value);
        if (interface_type(value.type))
            return interface_payload(p, value, reference, at);
    }
    VType source_sum = single_pointer_target(value.type);
    if (p->unsafe && sum_type(source_sum) && record_type(target)) {
        const VRecord *sum = record_of(source_sum);
        int index = sum_variant_index(sum, target, (CfStr){0});
        if (index >= 0) {
            guard_or_panic(p, value.wire, "cannot cast a nil sum reference");
            return record_at(p, value, reference, sum->fields[index].offset);
        }
    }
    VType source_array = array_pointer_target(value.type);
    bool plain_record = comptime_struct_type(target) && !borrows_array(target);
    if (source_array && (scalar_pointer_target(reference) || underlying(reference) == VT_C_STRING || plain_record)) {
        if (!p->unsafe) cf_die(at, "V: casting an array reference to an element pointer requires unsafe");
        guard_or_panic(p, value.wire, "cannot cast a nil array reference to an element pointer");
        value.type = source_array;
        VValue result = {.type = reference, .wire = array_data(p, value)};
        if (array_of(source_array).element == VT_BYTE && byte_buffer_pointer(reference))
            result.buffer_capacity = array_capacity(p, value).wire + 1;
        return result;
    }
    if (pointer_type(reference) && record_type(value.type)) {
        const char *name = pointer_types.data[underlying(reference) - VT_POINTER_BASE].name;
        if (!strncmp(name, "&C.", 3)) {
            VType layout = host_c_record_type((VToken){cf_str_cstr(name + 3), V_NAME, at});
            if (!p->unsafe) cf_die(at, "V: casting a struct to a C reference requires unsafe");
            if (!layout || !c_record_layout_matches(record_of(value.type), record_of(layout)))
                cf_die(at, "V: '%s' does not match the host layout of '%s'", type_name(value.type), name + 1);
            value.type = reference;
            return value;
        }
    }
    if (sum_type(target) && value.type != reference && value.type != VT_NIL) {
        layout_record(p, record_of(target));
        if (sum_variant_index(record_of(target), value.type, value.numeric_spelling) >= 0)
            value = pack_sum(p, target, value, at);
    }
    if ((alias_type(target) || sum_type(target)) && record_type(target) &&
        underlying(target) == underlying(value.type)) {
        VValue storage = retain_record_storage(p, value, at);
        storage.type = reference;
        return storage;
    }
    if (!interface_type(target) || value.type == reference || value.type == VT_NIL)
        return coerce(p, reference, value, at, true);

    VValue boxed = coerce(p, target, value, at, false);
    /* V can explicitly free this wrapper. Its payload keeps its original owner. */
    VValue size = constant(p, VT_USIZE, record_of(target)->size);
    VValue storage = allocate_bytes(p, size, "cannot allocate V interface reference");
    copy_record(p, record_at(p, storage, target, 0), boxed);
    storage.type = reference;
    return storage;
}

static VValue prefix(VParser *p) {
    VToken tok = token(p);
    uint32_t start = g_cf.node_count;
    if (tok.kind == '&' && peek(p) == '[') {
        v_advance(&p->lex);
        if (peek(p) != ']' && !fixed_array_type_followed_by(p->lex, '{') &&
            !fixed_array_type_followed_by(p->lex, '('))
            return postfix(p, new_array_reference(p, VT_VOID, tok.line), start, false);
        VType pointer = typed_pointer_tag(parse_type(p), 1, tok.line);
        VType target = array_pointer_target(pointer);
        if (kind(p) == '{') return postfix(p, new_array_reference(p, target, tok.line), start, false);
        expect(p, '(', "'(' after array pointer type");
        VValue value = expression(p, 1);
        expect(p, ')', "')' after array pointer operand");
        if (p->unsafe && underlying(value.type) == VT_POINTER)
            return postfix(p, (VValue){.type = pointer, .wire = value.wire}, start, false);
        VType array = array_type(value.type) ? value.type : array_pointer_target(value.type);
        if (!array || underlying(array) != underlying(target))
            cf_die(tok.line, "V: array pointer conversion requires an array with the same type");
        value = mutable_argument(p, value);
        value.type = pointer;
        value.writable = false;
        return postfix(p, value, start, false);
    }
    if (take(p, '&')) {
        if (kind(p) == '{') return postfix(p, new_literal_reference(p, VT_VOID, tok.line), start, false);
        if (kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("map")) &&
            peek(p) == '[' && find_local(p, token(p).text) < 0) {
            VLexer type_start = p->lex;
            VType type = parse_type(p);
            if (kind(p) == '{') return postfix(p, new_literal_reference(p, type, tok.line), start, false);
            p->lex = type_start;
            return postfix(p, cast_reference(p, 1, tok.line), start, false);
        }
        if (kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("typeof")) && peek(p) == '(') {
            VLexer saved = p->lex;
            VType type = parse_type(p);
            if (kind(p) == '{') {
                if (pointer_type(type)) type = single_pointer_target(type);
                return postfix(p, new_literal_reference(p, type, tok.line), start, false);
            }
            p->lex = saved;
        }
        if (reference_type_followed_by(p, '{')) {
            bool generic = bound_type(p, token(p).text) != VT_VOID;
            VType type = parse_type(p);
            if (generic && pointer_type(type) && peek(p) == '}') {
                v_advance(&p->lex);
                v_advance(&p->lex);
                VType pointer = typed_pointer_tag(type, 1, tok.line);
                return postfix(p, generic_pointer_literal(p, pointer, tok.line), start, false);
            }
            return postfix(p, new_literal_reference(p, type, tok.line), start, false);
        }
        if (reference_type_followed_by(p, '(') && find_function(p, current_module(p), token(p).text, VT_VOID) < 0)
            return postfix(p, cast_reference(p, 1, tok.line), start, false);
        VValue address = variable_address(p, tok.line);
        address.pointer_identity = true;
        return address;
    }
    if (take(p, V_AND)) return postfix(p, cast_reference(p, 2, tok.line), start, false);
    if (take(p, '*')) {
        int local = kind(p) == V_NAME ? find_local(p, token(p).text) : -1;
        if (local >= 0 && (p->locals[local].iteration_ref ||
            (p->locals[local].mutable_parameter && interface_type(p->locals[local].type))) &&
            !pointer_type(p->locals[local].type) &&
            peek(p) != '.' && peek(p) != '[' && peek(p) != '(' && peek(p) != '?') {
            v_advance(&p->lex);
            return local_value(p, local);
        }
        if (local >= 0 && p->locals[local].element_borrow) {
            if (p->in_defer) cf_die(tok.line, "V: a local array element reference cannot be used in defer");
            VType type = p->locals[local].type;
            v_advance(&p->lex);
            return load_field(p, read_slot(p, type, local), &(VField){.type = single_pointer_target(type)});
        }
        VValue address = narrow_option_member(p, prefix(p));
        VType target = single_pointer_target(address.type);
        if (option_type(target)) {
            if (!p->unsafe) guard_or_panic(p, address.wire, "cannot dereference a nil option reference");
            return record_at(p, address, target, 0);
        }
        if (underlying(target) == VT_STRING) return read_string_reference(p, address, target);
        VType pointee = callback_type(target) ? target : scalar_pointer_target(address.type);
        if (pointee) {
            if (!p->unsafe && !address.sort_reference)
                guard_or_panic(p, address.wire, "cannot dereference a nil pointer");
            return load_field(p, address, &(VField){.type = pointee});
        }
        if (array_type(target)) {
            uint16_t valid = compare(p, CC_NE, address, constant(p, VT_POINTER, 0)).wire;
            guard_or_panic(p, valid, "cannot dereference a nil array reference");
            return snapshot_array(p, record_at(p, address, underlying(target), 0));
        }
        if (record_type(target)) {
            guard_or_panic(p, address.wire, "cannot dereference a nil struct reference");
            return snapshot_record(p, record_at(p, address, target, 0));
        }
        if (address.borrowed_array && array_type(address.type))
            return record_at(p, address, underlying(address.type), 0);
        cf_die(tok.line, "V: dereferencing requires a typed reference");
    }
    if (take(p, '!') || take(p, '+') || take(p, '-') || take(p, '~')) {
        VLexer after = p->lex;
        v_advance(&after);
        bool power = infix_kind(&after) == V_POWER;
        if (tok.kind == '-' && kind(p) == V_INTEGER && !power) {
            VToken number = expect(p, V_INTEGER, "an integer");
            return postfix(p, runtime_integer_literal(p, number, true), start, false);
        }
        if (tok.kind == '-' && kind(p) == V_FLOAT && !power) {
            VToken number = expect(p, V_FLOAT, "a float");
            VValue value = untyped_float_constant(p, -float_literal(number));
            value.numeric_literal = true;
            return postfix(p, value, start, false);
        }
        VType expected = expected_expression_type(p);
        VValue arg = expected && p->bindings ? typed_expression(p, 6, expected) : expression(p, 6);
        if (tok.kind == '!') {
            require_type(tok.line, VT_BOOL, arg);
            return (VValue){.type = VT_BOOL, .wire = emit(p, OP_LNOT, FLAG_PURE | FLAG_BOOL, 0,
                                                         arg.wire, WIRE_NONE, WIRE_NONE, 0),
                            .narrow_if_true = arg.narrow_if_false, .narrow_if_false = arg.narrow_if_true};
        }
        if (int128_type(arg.type)) {
            if (tok.kind == '+') return arg;
            VInt128 bits = int128_parts(p, arg);
            if (tok.kind == '-') bits = int128_negate(p, bits);
            else bits = (VInt128){op(p, OP_BITNOT, bits.lo, WIRE_NONE), op(p, OP_BITNOT, bits.hi, WIRE_NONE)};
            return int128_value(p, arg.type, bits);
        }
        arg.type = numeric_base(arg.type);
        if (tok.kind == '+') {
            if (!integer_width(arg.type) && !floating(arg.type))
                cf_die(tok.line, "V: unary + requires a numeric operand");
            return arg;
        }
        if (tok.kind == '-' && arg.untyped_float) {
            int64_t bits = g_cf.consts[g_cf.nodes[arg.wire].imm];
            double number;
            memcpy(&number, &bits, sizeof(number));
            return untyped_float_constant(p, -number);
        }
        if (tok.kind == '-' && floating(arg.type)) return float_op(p, OP_FNEG, arg, WIRE_NONE);
        if (!integer_width(arg.type) && !(tok.kind == '~' && (arg.type == array_flags_type || flag_enum_type(arg.type))))
            require_type(tok.line, VT_INT, arg);
        uint16_t wire = op(p, tok.kind == '-' ? OP_NEG : OP_BITNOT, arg.wire, WIRE_NONE);
        return normalize_register(p, (VValue){.type = arg.type, .wire = wire});
    }
    if (take(p, V_ARROW)) {
        VValue channel = postfix(p, operand(p), start, true);
        bool optional = kind(p) == V_OR_BLOCK || kind(p) == '?' || (kind(p) == '{' && p->depth == p->guard_depth);
        VValue item = receive_channel(p, channel, optional, tok.line, (VValue){0}, 0);
        if (take(p, V_OR_BLOCK))
            item = check_option_value(p, item, tok.line, true, discard_fallback_value(p), &channel);
        return postfix(p, item, start, false);
    }
    return postfix(p, operand(p), start, false);
}

static VValue map_equality(VParser *p, VValue lhs, VValue rhs, int at) {
    const VRecord *record = record_of(lhs.type);
    VValue keys = load_field(p, lhs, &record->fields[0]);
    VValue other_keys = load_field(p, rhs, &record->fields[0]);
    VValue length = array_length(p, keys), other_length = array_length(p, other_keys);
    uint16_t result = typed_slot(p, VT_BOOL);
    uint32_t done = label(p), next = label(p), equal = label(p);
    VValue zero = constant(p, VT_INT, 0);
    write_slot(p, result, constant(p, VT_BOOL, false));
    branch(p, OP_BRNZ, compare(p, CC_NE, length, other_length).wire, done);
    uint16_t cursor = typed_slot(p, VT_INT);
    write_slot(p, cursor, zero);
    mark(p, next);
    VValue index = read_slot(p, VT_INT, cursor);
    VType element = array_of(record->fields[1].type).element;
    bool aggregate = array_type(element) || record_type(element);
    if (aggregate) {
        keys = load_field(p, lhs, &record->fields[0]);
        other_keys = load_field(p, rhs, &record->fields[0]);
        length = array_length(p, keys);
    }
    branch(p, OP_BRNZ, compare(p, CC_GE, index, length).wire, equal);
    VValue key = load_element(p, keys, index);
    if (aggregate && array_type(key.type)) key = snapshot_fixed_array(p, key);
    VValue other_index = map_key_index(p, key, other_keys);
    branch(p, OP_BRNZ, compare(p, CC_LT, other_index, zero).wire, done);
    VValue a = load_element(p, load_field(p, lhs, &record->fields[1]), index);
    VValue b = load_element(p, load_field(p, rhs, &record->fields[1]), other_index);
    branch(p, OP_BRZ, field_equality(p, a, b, at).wire, done);
    if (aggregate) {
        /* A nested == method may delete entries on either side. V tests
         * right-hand membership after the comparison. Our dense arrays
         * shift on deletion, so revisit the current slot if its key moved. */
        VValue current = map_key_index(p, key, load_field(p, rhs, &record->fields[0]));
        branch(p, OP_BRNZ, compare(p, CC_LT, current, zero).wire, done);
        keys = load_field(p, lhs, &record->fields[0]);
        branch(p, OP_BRNZ, compare(p, CC_GE, index, array_length(p, keys)).wire, equal);
        branch(p, OP_BRZ, map_key_equality(p, key, load_element(p, keys, index), at).wire, next);
    }
    write_slot(p, cursor, int_op(p, OP_ADD, index, constant(p, VT_INT, 1)));
    jump(p, next);
    mark(p, equal);
    write_slot(p, result, constant(p, VT_BOOL, true));
    mark(p, done);
    return read_slot(p, VT_BOOL, result);
}

static VValue interface_equality(VParser *p, VValue lhs, VValue rhs, int at) {
    if (p->interface_equal_core < 0) {
        if (g_cf.core_count == MAX_CORES) cf_die(at, "V: too many functions for interface equality");
        int id = p->interface_equal_core = (int)g_cf.core_count++;
        functions[id] = (VFunction){0};
        IPCore *core = &g_cf.cores[id];
        cf_reset_core(core);
        strcpy(core->name, ".Lcf_v_interface_equal");
        core->is_static = true;
        core->no_inline = true;
        core->ret_type = abi_type(VT_BOOL);
        core->num_params = 2;
        core->param_offset = cf_reserve_param_types(2);
        g_cf.param_types[core->param_offset] = abi_type(VT_POINTER);
        g_cf.param_types[core->param_offset + 1] = abi_type(VT_POINTER);
    }
    return call(p, OP_CORE_CALL, p->interface_equal_core, VT_BOOL, (VValue[]){lhs, rhs}, 2, 2);
}

/* A comparison can precede the code that boxes its operands. Emit the
 * dispatch after walking the reachable functions, when their tags are known. */
static void lower_interface_equality(VParser *p) {
    p->core = &g_cf.cores[p->interface_equal_core];
    p->core->start_node = g_cf.node_count;
    p->bindings = 0;
    p->local = -1;
    VValue lhs = read_slot(p, VT_POINTER, typed_slot(p, VT_POINTER));
    VValue rhs = read_slot(p, VT_POINTER, typed_slot(p, VT_POINTER));
    VValue tag = load_field(p, lhs, &sum_tag_field);
    VValue other = load_field(p, rhs, &sum_tag_field);
    uint32_t different = label(p), equal = label(p);
    branch(p, OP_BRNZ, compare(p, CC_NE, tag, other).wire, different);
    for (size_t i = 0; i < interface_tags.count; i++) {
        VType type = interface_tags.data[i];
        uint32_t next = label(p);
        branch(p, OP_BRNZ, compare(p, CC_NE, tag, constant(p, VT_INT, type)).wire, next);
        VField field = {.type = record_type(type) ? VT_POINTER : type, .offset = 8};
        VValue a = load_field(p, lhs, &field), b = load_field(p, rhs, &field);
        if (record_type(type)) {
            branch(p, OP_BRNZ, compare(p, CC_EQ, a, b).wire, equal);
            branch(p, OP_BRZ, a.wire, different);
            branch(p, OP_BRZ, b.wire, different);
            a.type = b.type = type;
            p->file = record_of(type)->file;
        }
        VValue result = field_equality(p, a, b, line(p));
        emit(p, OP_RET, FLAG_BOOL, 0, result.wire, WIRE_NONE, WIRE_NONE, 0);
        mark(p, next);
    }
    /* Two empty interfaces have no concrete type. */
    branch(p, OP_BRNZ, tag.wire, different);
    mark(p, equal);
    emit(p, OP_RET, FLAG_BOOL, 0, constant(p, VT_BOOL, true).wire, WIRE_NONE, WIRE_NONE, 0);
    mark(p, different);
    emit(p, OP_RET, FLAG_BOOL, 0, constant(p, VT_BOOL, false).wire, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
}

static VValue compare_record_fields(VParser *p, VValue lhs, VValue rhs, int at);
static void set_map_entry(VParser *p, VValue map, VValue key, VValue value);

static void lower_record_helper(VParser *p, VRecordHelper helper) {
    p->core = &g_cf.cores[helper.id];
    p->core->start_node = g_cf.node_count;
    p->local = -1;
    p->bindings = 0;
    p->file = record_type(helper.type) ? record_of(helper.type)->file : 0;
    VValue a = read_slot(p, helper.type, typed_slot(p, VT_POINTER));
    if (helper.operation == V_INTERFACE_CAST || helper.operation == V_ERROR_CAST) {
        bool error = helper.operation == V_ERROR_CAST;
        VValue source = read_slot(p, error ? VT_ERROR : VT_POINTER, typed_slot(p, VT_POINTER));
        VValue tag = error ? error_tag(p, source) : load_field(p, source, &sum_tag_field);
        const VDynamicTags *tags = error ? &error_tags : &interface_tags;
        uint32_t matched = label(p);
        for (size_t i = 0; i < tags->count; i++) {
            VType type = tags->data[i];
            if (!comptime_implements(p, type, helper.type)) continue;
            uint32_t next = label(p);
            branch(p, OP_BRNZ, compare(p, CC_NE, tag, constant(p, VT_INT, type)).wire, next);
            branch(p, OP_BRZ, a.wire, matched);
            bool reference = record_type(type);
            if (reference) type = typed_pointer_tag(type, 1, line(p));
            VValue payload = interface_payload(p, source, type, line(p));
            copy_record(p, a, bind_interface(p, helper.type, payload, line(p), false, reference));
            jump(p, matched);
            mark(p, next);
        }
        emit(p, OP_RET, FLAG_BOOL, 0, constant(p, VT_BOOL, 0).wire, WIRE_NONE, WIRE_NONE, 0);
        mark(p, matched);
        emit(p, OP_RET, FLAG_BOOL, 0, constant(p, VT_BOOL, 1).wire, WIRE_NONE, WIRE_NONE, 0);
    } else if (helper.operation == V_SCALAR_STR) {
        a.type = VT_POINTER;
        VValue item = load_field(p, a, &(VField){.type = helper.type});
        VValue text = interpolated_value(p, item, line(p));
        emit(p, OP_RET, 0, 0, text.wire, WIRE_NONE, WIRE_NONE, 0);
    } else if (helper.operation == V_RECORD_TYPE_NAME) {
        const VRecord *record = record_of(helper.type);
        VValue tag = load_field(p, a, &sum_tag_field);
        size_t count = record->is_interface ? interface_tags.count : record->field_count;
        for (size_t i = 0; i < count; i++) {
            VType type = record->is_interface ? interface_tags.data[i] : record->fields[i].type;
            uint32_t next = label(p);
            VValue key = constant(p, VT_INT, record->is_interface ? type : i);
            branch(p, OP_BRNZ, compare(p, CC_NE, tag, key).wire, next);
            /* A variant's first token may be a type parameter or only the
             * start of a composite type. Preserve explicit builtin spellings
             * when multiple numeric names share one representation. */
            CfStr spelling = record->is_interface ? (CfStr){0} : record->fields[i].name;
            VValue name = spelling.len && builtin_type((VToken){.text = spelling}) == type
                ? literal(p, v_store_string_text(spelling, line(p))) : string_constant(p, type_name(type));
            emit(p, OP_RET, 0, 0, name.wire, WIRE_NONE, WIRE_NONE, 0);
            mark(p, next);
        }
        emit(p, OP_RET, 0, 0, string_constant(p, "nil").wire, WIRE_NONE, WIRE_NONE, 0);
    } else if (helper.operation == V_RECORD_DISPLAY || helper.operation == V_RECORD_STR) {
        bool boxed = helper.operation == V_RECORD_STR;
        VValue parent = boxed ? constant(p, VT_POINTER, 0) : read_slot(p, VT_POINTER, typed_slot(p, VT_POINTER));
        VValue indent = boxed ? constant(p, VT_INT, 0) : read_slot(p, VT_INT, typed_slot(p, VT_INT));
        begin_array_scope(p);
        VValue text = render_record(p, a, parent, indent, boxed, line(p));
        end_array_scope(p);
        emit(p, OP_RET, 0, 0, text.wire, WIRE_NONE, WIRE_NONE, 0);
    } else if (helper.operation == V_MAP_SET || helper.operation == V_MAP_INDEX) {
        const VRecord *map = record_of(helper.type);
        VType key_type = array_of(map->fields[0].type).element;
        VValue key = read_slot(p, key_type, typed_slot(p, key_type));
        if (helper.operation == V_MAP_INDEX) {
            VValue index = map_key_index(p, key, load_field(p, a, &map->fields[0]));
            emit(p, OP_RET, 0, 0, index.wire, WIRE_NONE, WIRE_NONE, 0);
        } else {
            VType item = array_of(map->fields[1].type).element;
            set_map_entry(p, a, key, read_slot(p, item, typed_slot(p, item)));
            emit(p, OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        }
    } else {
        VValue b = read_slot(p, helper.type, typed_slot(p, VT_POINTER));
        if (helper.operation == V_RECORD_EQUAL) {
            VValue result = compare_record_fields(p, a, b, line(p));
            emit(p, OP_RET, FLAG_BOOL, 0, result.wire, WIRE_NONE, WIRE_NONE, 0);
        } else {
            lower_record_copy(p, a, b, helper.operation);
        }
    }
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
}

static VValue record_equality(VParser *p, VValue lhs, VValue rhs, int at) {
    rhs = coerce(p, lhs.type, rhs, at, false);
    const VRecord *record = record_of(lhs.type);
    if (int128_type(lhs.type)) {
        lhs.type = rhs.type = VT_POINTER;
        VValue args[] = {lhs, rhs, constant(p, VT_USIZE, record->size)};
        VValue order = native_call(p, "memcmp", VT_INT, args, 3, 3);
        return compare(p, CC_EQ, order, constant(p, VT_INT, 0));
    }
    if (record->is_interface) return interface_equality(p, lhs, rhs, at);
    if (record->is_union || record->type == VT_ARRAY_VIEW)
        cf_die(at, "V: unsupported comparison of %s", type_name(lhs.type));
    if (record->has_array || (record->is_option && record_type(single_pointer_target(record->fields[0].type)))) {
        uint16_t id = record_helper(lhs.type, V_RECORD_EQUAL, at);
        return call(p, OP_CORE_CALL, id, VT_BOOL, (VValue[]){lhs, rhs}, 2, 2);
    }
    return compare_record_fields(p, lhs, rhs, at);
}

static VValue compare_record_fields(VParser *p, VValue lhs, VValue rhs, int at) {
    const VRecord *record = record_of(lhs.type);
    enter(p);
    if (record->is_map) {
        VValue result = map_equality(p, lhs, rhs, at);
        p->depth--;
        return result;
    }
    uint16_t result = typed_slot(p, VT_BOOL);
    uint32_t done = label(p);
    VValue no = constant(p, VT_BOOL, false), yes = constant(p, VT_BOOL, true);
    write_slot(p, result, no);
    if (record->is_sum) {
        VValue tag = load_field(p, lhs, &sum_tag_field);
        VValue other = load_field(p, rhs, &sum_tag_field);
        branch(p, OP_BRNZ, compare(p, CC_NE, tag, other).wire, done);
        if (record->is_option) {
            write_slot(p, result, yes);
            branch(p, OP_BRZ, tag.wire, done);
        }
        for (uint32_t i = 0; i < record->field_count; i++) {
            uint32_t next = label(p);
            uint32_t variant = record->is_option ? 1 : i;
            branch(p, OP_BRNZ, compare(p, CC_NE, tag, constant(p, VT_INT, variant)).wire, next);
            const VField *field = &record->fields[i];
            VValue a = load_field(p, lhs, field), b = load_field(p, rhs, field);
            VType target = single_pointer_target(field->type);
            if (record->is_option && comptime_struct_type(target)) {
                VToken eq = {CF_STR_LIT("=="), V_EQ, at};
                int method = find_comparison_method(p, a, eq);
                write_slot(p, result, lower_record_comparison(p, method, eq, a, b));
            } else {
                write_slot(p, result, field_equality(p, a, b, at));
            }
            jump(p, done);
            mark(p, next);
        }
        write_slot(p, result, no);
    } else {
        for (uint32_t i = 0; i < record->field_count; i++) {
            const VField *field = &record->fields[i];
            VValue a = load_field(p, lhs, field), b = load_field(p, rhs, field);
            branch(p, OP_BRZ, field_equality(p, a, b, at).wire, done);
        }
        write_slot(p, result, yes);
    }
    mark(p, done);
    p->depth--;
    return read_slot(p, VT_BOOL, result);
}

static VValue compare_arrays(VParser *p, VValue lhs, VValue rhs, int at, bool map_keys) {
    if (underlying(lhs.type) != underlying(rhs.type)) require_type(at, lhs.type, rhs);
    enter(p);
    VType element = array_of(lhs.type).element;
    VValue length = array_length(p, lhs), other_length = array_length(p, rhs);
    uint16_t result = typed_slot(p, VT_BOOL);
    uint32_t done = label(p);
    VValue no = constant(p, VT_BOOL, 0), yes = constant(p, VT_BOOL, 1);
    write_slot(p, result, no);
    branch(p, OP_BRNZ, compare(p, CC_NE, length, other_length).wire, done);
    write_slot(p, result, yes);
    branch(p, OP_BRZ, length.wire, done);
    if (integer_width(underlying(element)) || underlying(element) == VT_BOOL ||
        (map_keys && !array_type(element) && underlying(element) != VT_STRING)) {
        VValue stride = constant(p, VT_USIZE, element_stride(element));
        VValue args[] = {
            {.type = VT_POINTER, .wire = array_data(p, lhs)},
            {.type = VT_POINTER, .wire = array_data(p, rhs)},
            {.type = VT_USIZE, .wire = op(p, OP_MUL, length.wire, stride.wire)},
        };
        VValue order = native_call(p, "memcmp", VT_INT, args, 3, 3);
        write_slot(p, result, compare(p, CC_EQ, order, constant(p, VT_INT, 0)));
    } else {
        uint16_t cursor = typed_slot(p, VT_INT);
        uint32_t compare_next = label(p), different = label(p);
        write_slot(p, cursor, constant(p, VT_INT, 0));
        mark(p, compare_next);
        VValue index = read_slot(p, VT_INT, cursor);
        branch(p, OP_BRNZ, compare(p, CC_GE, index, length).wire, done);
        VValue a = load_element(p, lhs, index), b = load_element(p, rhs, index);
        VValue equal = map_keys ? map_key_equality(p, a, b, at) : field_equality(p, a, b, at);
        branch(p, OP_BRZ, equal.wire, different);
        write_slot(p, cursor, int_op(p, OP_ADD, index, constant(p, VT_INT, 1)));
        jump(p, compare_next);
        mark(p, different);
        write_slot(p, result, no);
    }
    mark(p, done);
    p->depth--;
    return read_slot(p, VT_BOOL, result);
}

static VValue array_equality(VParser *p, VValue lhs, VValue rhs, int at) {
    return compare_arrays(p, lhs, rhs, at, false);
}

static VValue map_key_equality(VParser *p, VValue lhs, VValue rhs, int at) {
    if (int128_type(lhs.type)) return int128_compare(p, CC_EQ, lhs, rhs);
    if (array_type(lhs.type)) return compare_arrays(p, lhs, rhs, at, true);
    if (!floating(lhs.type)) return compare(p, CC_EQ, lhs, rhs);
    /* V map lookup uses the stored floating-point representation as the key. */
    uint32_t size = cf_type_size(abi_type(lhs.type));
    VValue a = stack_value(p, VT_POINTER, reserve_stack(p, size, size));
    VValue b = stack_value(p, VT_POINTER, reserve_stack(p, size, size));
    VField field = {.type = lhs.type};
    store_field(p, a, &field, lhs);
    store_field(p, b, &field, rhs);
    VValue args[] = {a, b, constant(p, VT_USIZE, size)};
    VValue order = native_call(p, "memcmp", VT_INT, args, 3, 3);
    return compare(p, CC_EQ, order, constant(p, VT_INT, 0));
}

static VValue field_equality(VParser *p, VValue lhs, VValue rhs, int at) {
    VToken token = {CF_STR_LIT("=="), V_EQ, at};
    int method = find_comparison_method(p, lhs, token);
    if (method >= 0) return lower_record_comparison(p, method, token, lhs, rhs);
    if (array_type(lhs.type)) return array_equality(p, lhs, rhs, at);
    if (record_type(lhs.type)) return record_equality(p, lhs, rhs, at);
    return compare(p, CC_EQ, lhs, rhs);
}

static VValue range_compare(VParser *p, uint8_t test, VValue value, VValue bound, int at) {
    value.type = numeric_base(value.type);
    bound.type = numeric_base(bound.type);
    if (integer_width(value.type) && integer_width(bound.type)) {
        if (value.type != VT_USIZE) value.type = VT_I64;
        if (bound.type != VT_USIZE) bound.type = VT_I64;
        return compare_integers(p, test, value, bound);
    }
    if ((floating(value.type) || integer_width(value.type)) && (floating(bound.type) || integer_width(bound.type))) {
        VType common = numeric_width(value, bound);
        value = coerce(p, common, value, at, false);
        bound = coerce(p, common, bound, at, false);
        return compare(p, test, value, bound);
    }
    cf_die(at, "V: range membership requires numeric values");
}

static VValue range_membership(VParser *p, VValue value, VValue lower, VToken token, int precedence) {
    uint16_t slot = typed_slot(p, VT_BOOL);
    uint32_t done = label(p);
    VValue in_range = range_compare(p, CC_GE, value, lower, token.line);
    write_slot(p, slot, in_range);
    branch(p, OP_BRZ, in_range.wire, done);
    VValue upper = expression(p, precedence + 1);
    write_slot(p, slot, range_compare(p, CC_LT, value, upper, token.line));
    mark(p, done);
    VValue result = read_slot(p, VT_BOOL, slot);
    if (token.kind == V_NOT_IN)
        result.wire = emit(p, OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, result.wire, WIRE_NONE, WIRE_NONE, 0);
    return result;
}

/* Infer a collection literal's element types from the other operand without
 * emitting that operand first. A propagated call may have side effects. */
static VType collection_operand_hint(VParser *p, int min_prec) {
    int open = kind(p);
    if ((open != '[' && open != '{') || min_prec > precedence(V_EQ)) return VT_VOID;
    VLexer after = p->lex;
    if (!v_skip_group(&after, open)) return VT_VOID;
    if (after.token.kind != V_EQ && after.token.kind != V_NE) return VT_VOID;
    v_advance(&after);
    VType type = inference_expression(p, &after, precedence(V_EQ) + 1, 0).type;
    if (open == '{') return map_type(type) ? type : VT_VOID;
    return array_type(type) && !array_of(type).length ? type : VT_VOID;
}

static VType enum_operand_hint(VParser *p, int min_prec) {
    VLexer after = p->lex;
    if (after.token.kind == '.') {
        v_advance(&after);
        if (!word_token(after.token)) return VT_VOID;
        v_advance(&after);
    } else if (after.token.kind == '(') {
        VLexer inner = after;
        do v_advance(&inner); while (inner.token.kind == '(');
        if (inner.token.kind != '.' && inner.token.kind != V_IF && inner.token.kind != V_MATCH)
            return VT_VOID;
        if (!v_skip_group(&after, '(')) return VT_VOID;
    } else return VT_VOID;

    int operation = after.token.kind;
    int prec = precedence(operation);
    bool membership = operation == V_IN || operation == V_NOT_IN;
    bool equality = operation == V_EQ || operation == V_NE;
    if (prec < min_prec || (!membership && !equality && !flag_bit_operation(arith_op(operation))))
        return VT_VOID;
    v_advance(&after);
    VType type = inference_expression(p, &after, prec + 1, 0).type;
    if (membership) {
        VType map = map_pointer_target(type);
        if (map) type = map;
        if (map_type(type)) type = record_of(type)->fields[0].type;
        type = array_type(type) ? array_of(type).element : VT_VOID;
    } else if (equality && !enum_type(type)) {
        type = scalar_pointer_target(type);
    }
    return enum_type(type) ? type : VT_VOID;
}

static CfStr variant_spelling(const VParser *p, VToken name);

static VValue expression(VParser *p, int min_prec) {
    int start_line = line(p);
    unsigned indent = p->lex.indent;
    enter(p);
    int mutable_local = -1;
    bool mutable_test = p->in_if_condition && take(p, V_MUT);
    if (mutable_test) {
        VToken name = token(p);
        int index = find_local(p, name.text);
        if (index < 0 || (!p->locals[index].mutable && !pointer_type(p->locals[index].type)))
            cf_die(name.line, "V: expected a mutable variant");
        if (peek(p) == V_IS && sum_type(p->locals[index].type)) mutable_local = index;
    }
    VType expected = p->expected_enum;
    VType hint = enum_operand_hint(p, min_prec);
    if (hint) p->expected_enum = hint;
    /* A null comparison does not construct a reference. Keep bare nil
     * confined to the comparison itself, in either operand order. */
    bool nil_left = kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("nil")) &&
                    min_prec <= precedence(V_EQ) && (peek(p) == V_EQ || peek(p) == V_NE);
    if (nil_left) v_advance(&p->lex);
    VType collection = collection_operand_hint(p, min_prec);
    VValue lhs = nil_left ? constant(p, VT_NIL, 0) :
                 array_type(collection) ? array_literal(p, collection) :
                 map_type(collection) ? map_literal(p, collection) : prefix(p);
    p->expected_enum = expected;
    for (int prec; (prec = precedence(infix_kind(&p->lex))) >= min_prec;) {
        if (word_token(token(p)) && peek(p) == ':') break;
        /* At the same indentation a signed value starts a new statement. */
        if (p->lex.newline_before && (kind(p) == '-' || kind(p) == '+') && p->lex.indent <= indent) break;
        if (kind(p) == '*' && line(p) > start_line && assignment_start(p)) break;
        VToken tok = read_infix(&p->lex);
        if (p->sort_order && p->sort_order->comparison == tok.text.ptr) p->sort_order->side = 1;
        if (tok.kind == V_ARROW) {
            if (!channel_type(lhs.type)) cf_die(tok.line, "V: send requires a channel");
            VType element = channel_of(lhs.type)->element;
            VValue item = coerce(p, element, typed_expression(p, 1, element), tok.line, false);
            if (borrows_array(element))
                item = copy_array_value(p, item, application_allocations(p, tok.line), V_RECORD_SHARE);
            send_channel(p, lhs, item);
            lhs = (VValue){.type = VT_VOID, .wire = WIRE_NONE};
            continue;
        }
        if ((tok.kind == V_IS || tok.kind == V_NOT_IS) && underlying(lhs.type) == VT_ERROR &&
            kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("none"))) {
            v_advance(&p->lex);
            lhs = compare(p, tok.kind == V_IS ? CC_EQ : CC_NE, error_tag(p, lhs), constant(p, VT_INT, 0));
            continue;
        }
        if (tok.kind == V_IS || tok.kind == V_NOT_IS) {
            CfStr spelling = variant_spelling(p, token(p));
            VType target = parse_type(p);
            VType sum_ref = single_pointer_target(lhs.type);
            lhs = variant_receiver(p, lhs);
            /* A test on &Sum can spell its inline record variant as &Record.
             * An explicitly declared pointer variant still takes precedence. */
            VType pointee = single_pointer_target(target);
            if (sum_type(sum_ref) && record_type(pointee) &&
                sum_variant_index(record_of(sum_ref), target, spelling) < 0 &&
                sum_variant_index(record_of(sum_ref), pointee, (CfStr){0}) >= 0) {
                target = pointee;
                spelling = (CfStr){0};
            }
            if (sum_type(lhs.type)) lhs = narrow_variant_until(p, lhs, tok.line, target, spelling);
            uint32_t fact = save_narrowing((VNarrowing){.address = lhs.wire, .target = target, .spelling = spelling,
                .mutable_local = mutable_local + 1, .mutable_test = mutable_test,
                .interface_check = interface_type(lhs.type) || underlying(lhs.type) == VT_ERROR}, tok.line);
            mutable_local = -1;
            mutable_test = false;
            lhs = variant_test(p, lhs, target, spelling, tok);
            if (tok.kind == V_IS) lhs.narrow_if_true = fact;
            else lhs.narrow_if_false = fact;
            continue;
        }
        if (tok.kind == V_AND || tok.kind == V_OR) {
            require_type(tok.line, VT_BOOL, lhs);
            uint16_t result = slot(p);
            uint32_t end = label(p);
            write_slot(p, result, lhs);
            bool and = tok.kind == V_AND;
            branch(p, and ? OP_BRZ : OP_BRNZ, lhs.wire, end);
            uint32_t outer = p->narrowing;
            p->narrowing = join_narrowing(outer, and ? lhs.narrow_if_true : lhs.narrow_if_false,
                                                      tok.line);
            VValue rhs = typed_expression(p, prec + 1, VT_BOOL);
            p->narrowing = outer;
            require_type(tok.line, VT_BOOL, rhs);
            write_slot(p, result, rhs);
            mark(p, end);
            uint32_t fact = join_narrowing(and ? lhs.narrow_if_true : lhs.narrow_if_false,
                                           and ? rhs.narrow_if_true : rhs.narrow_if_false, tok.line);
            lhs = read_slot(p, VT_BOOL, result);
            if (and) lhs.narrow_if_true = fact;
            else lhs.narrow_if_false = member_only_facts(fact, tok.line);
            continue;
        }
        bool reference_comparison = prec == 3 && record_type(single_pointer_target(lhs.type));
        int comparison_method = prec == 3 && !reference_comparison ? find_comparison_method(p, lhs, tok) : -1;
        if (record_type(lhs.type) && lhs.writable &&
            (tok.kind == V_IN || tok.kind == V_NOT_IN ||
             (comparison_method >= 0 && !functions[comparison_method].borrow_receiver)))
            lhs = snapshot_record(p, lhs);
        bool equality = tok.kind == V_EQ || tok.kind == V_NE;
        VType lhs_enum_target = equality ? scalar_pointer_target(lhs.type) : VT_VOID;
        VType expected_rhs = enum_type(lhs_enum_target) ? lhs_enum_target : lhs.type;
        bool typed_rhs = enum_type(expected_rhs) ||
            (equality && record_type(lhs.type) && record_of(lhs.type)->anonymous_source && kind(p) == V_STRUCT) ||
            (equality && map_type(lhs.type) && kind(p) == '{') ||
            (equality && array_type(lhs.type) && (interface_type(array_of(lhs.type).element) ||
                enum_type(array_of(lhs.type).element) ||
                (kind(p) == '[' && (peek(p) == ']' || !array_of(lhs.type).length)))) ||
            (wide_integer(numeric_base(lhs.type)) && tok.kind != V_SHL && tok.kind != V_SHR && tok.kind != V_USHR);
        if (p->bindings && prec >= 4 && tok.kind != V_SHL && tok.kind != V_SHR && tok.kind != V_USHR &&
            !pointer_type(lhs.type) && !record_type(lhs.type)) {
            VType context = expected_expression_type(p);
            if (option_type(context)) context = record_of(context)->fields[0].type;
            if (integer_width(context) || floating(context) || (context == VT_STRING && tok.kind == '+')) {
                expected_rhs = context;
                typed_rhs = true;
            }
        }
        VValue rhs;
        if ((tok.kind == V_IN || tok.kind == V_NOT_IN) && take_empty_array(p)) {
            rhs = empty_array(p, array_tag(lhs.type, 0, tok.line));
        } else if (equality && (c_pointer(lhs.type) || callback_type(lhs.type)) &&
            kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("nil"))) {
            v_advance(&p->lex);
            rhs = constant(p, VT_NIL, 0);
        } else {
            int right_prec = rhs_precedence(tok.kind);
            rhs = typed_rhs ? typed_expression(p, right_prec, expected_rhs) : expression(p, right_prec);
        }
        if (!equality) {
            lhs = narrow_option_member(p, lhs);
            rhs = narrow_option_member(p, rhs);
        }
        if (equality && translated_file(p)) {
            if (array_type(lhs.type) && array_of(lhs.type).length && single_pointer_target(rhs.type))
                lhs = coerce(p, rhs.type, lhs, tok.line, false);
            else if (array_type(rhs.type) && array_of(rhs.type).length && single_pointer_target(lhs.type))
                rhs = coerce(p, lhs.type, rhs, tok.line, false);
        }
        if (equality && callback_type(lhs.type) && callback_type(rhs.type) &&
            compatible_callback(lhs.type, rhs.type, 0))
            rhs.type = lhs.type;
        if (equality && (((lhs.type == VT_NIL || lhs.type == VT_POINTER) && callback_type(rhs.type)) ||
                         ((rhs.type == VT_NIL || rhs.type == VT_POINTER) && callback_type(lhs.type))))
            lhs.type = rhs.type = VT_POINTER;
        /* Comparing an optional pointer with nil tests presence, even if a
         * present payload itself points to address zero. */
        if (equality && lhs.type == VT_NIL && option_type(rhs.type) && c_pointer(record_of(rhs.type)->fields[0].type)) {
            lhs.type = VT_NONE;
            nil_left = false;
        }
        if (equality && rhs.type == VT_NIL && option_type(lhs.type) && c_pointer(record_of(lhs.type)->fields[0].type))
            rhs.type = VT_NONE;
        if (equality && rhs.type == VT_NIL && lhs.record_reference) lhs.type = VT_POINTER;
        if (equality && lhs.type == VT_NIL && rhs.record_reference) rhs.type = VT_POINTER;
        if (nil_left && !c_pointer(rhs.type)) cf_die(tok.line, "V: nil comparison requires a pointer");
        nil_left = false;
        uint8_t arithmetic = arith_op(tok.kind);
        if (int128_type(lhs.type) && floating(rhs.type)) lhs = coerce(p, rhs.type, lhs, tok.line, false);
        if (int128_type(rhs.type) && floating(lhs.type)) rhs = coerce(p, lhs.type, rhs, tok.line, false);
        if ((int128_type(lhs.type) && (int128_type(rhs.type) || integer_width(numeric_base(rhs.type)))) ||
            (int128_type(rhs.type) && integer_width(numeric_base(lhs.type)))) {
            lhs = arithmetic ? int128_binary(p, arithmetic, lhs, rhs, tok.line)
                             : int128_compare(p, comparison(tok.kind), lhs, rhs);
            continue;
        }
        VValue overloaded = arithmetic_method(p, lhs, rhs, arithmetic, tok.line);
        if (overloaded.type) {
            lhs = overloaded;
            continue;
        }
        if (flag_enum_type(lhs.type) && flag_bit_operation(arithmetic)) {
            rhs = coerce(p, lhs.type, rhs, tok.line, false);
            lhs = (VValue){.type = lhs.type, .wire = op(p, arithmetic, lhs.wire, rhs.wire)};
            continue;
        }
        if (equality && lhs.type != VT_NONE && rhs.type != VT_NONE && option_type(lhs.type) != option_type(rhs.type)) {
            if (option_type(lhs.type)) rhs = pack_option(p, lhs.type, rhs, tok.line);
            else lhs = pack_option(p, rhs.type, lhs, tok.line);
        }
        if (equality && lhs.type != VT_NONE && rhs.type != VT_NONE && lhs.type != VT_NIL && rhs.type != VT_NIL &&
            interface_type(lhs.type) != interface_type(rhs.type) &&
            !interface_type(single_pointer_target(lhs.type)) && !interface_type(single_pointer_target(rhs.type))) {
            if (interface_type(lhs.type)) rhs = pack_interface(p, lhs.type, rhs, tok.line, true);
            else lhs = pack_interface(p, rhs.type, lhs, tok.line, true);
        }
        VType left_record = underlying(method_receiver_type(lhs.type));
        if (equality && (interface_type(left_record) || sum_type(left_record)) &&
            left_record == underlying(method_receiver_type(rhs.type)) &&
            (pointer_type(lhs.type) || pointer_type(rhs.type)) &&
            !lhs.pointer_identity && !rhs.pointer_identity) {
            if (pointer_type(lhs.type) && pointer_type(rhs.type)) {
                lhs = lower_record_comparison(p, -1, tok, lhs, rhs);
            } else {
                lhs = variant_receiver(p, lhs);
                rhs = variant_receiver(p, rhs);
                lhs = record_equality(p, lhs, rhs, tok.line);
                if (tok.kind == V_NE) lhs.wire = op(p, OP_LNOT, lhs.wire, WIRE_NONE);
            }
            continue;
        }
        if (reference_comparison &&
            underlying(method_receiver_type(lhs.type)) == underlying(method_receiver_type(rhs.type)))
            comparison_method = find_comparison_method(p, lhs, tok);
        if (comparison_method < 0 && tok.kind != V_IN && tok.kind != V_NOT_IN) {
            lhs.type = numeric_base(lhs.type);
            rhs.type = numeric_base(rhs.type);
        }
        bool mixed_reference = pointer_type(lhs.type) != pointer_type(rhs.type);
        bool compare_pointees = equality && left_record == underlying(method_receiver_type(rhs.type)) &&
            (mixed_reference || (reference_comparison && !lhs.pointer_identity && !rhs.pointer_identity)) &&
            comptime_struct_type(left_record) && record_of(left_record)->module != V_C_NAMESPACE;
        if (comparison_method >= 0 || compare_pointees) {
            lhs = lower_record_comparison(p, comparison_method, tok, lhs, rhs);
        } else if ((array_type(lhs.type) || (record_type(lhs.type) && record_type(rhs.type))) &&
                   (tok.kind == V_EQ || tok.kind == V_NE)) {
            lhs = array_type(lhs.type) ? array_equality(p, lhs, rhs, tok.line) : record_equality(p, lhs, rhs, tok.line);
            if (tok.kind == V_NE) lhs.wire = op(p, OP_LNOT, lhs.wire, WIRE_NONE);
        } else if (tok.kind == V_IN || tok.kind == V_NOT_IN) {
            if (take(p, V_RANGE)) {
                lhs = range_membership(p, lhs, rhs, tok, prec);
                continue;
            }
            VType target = map_pointer_target(rhs.type);
            if (target) rhs = read_map_reference(p, rhs, target);
            target = array_pointer_target(rhs.type);
            if (target) {
                guard_or_panic(p, rhs.wire, "nil array reference");
                rhs.type = target;
            }
            bool map = map_type(rhs.type);
            if (map) rhs = load_field(p, rhs, &record_of(rhs.type)->fields[0]);
            if (!array_type(rhs.type)) cf_die(tok.line, "V: membership requires an array or map");
            VType element = array_of(rhs.type).element;
            if (underlying(element) == VT_STRING && string_reference(lhs.type)) {
                guard_or_panic(p, lhs.wire, "nil string reference");
                lhs = read_string_reference(p, lhs, element);
            }
            if (!rune_integer_pair(lhs.type, element)) lhs = coerce(p, element, lhs, tok.line, false);
            VValue index = map ? map_key_index(p, lhs, rhs) : array_index_of(p, lhs, rhs);
            lhs = compare(p, tok.kind == V_NOT_IN ? CC_LT : CC_GE, index, constant(p, VT_INT, 0));
        } else if (tok.kind == '+' && underlying(lhs.type) == VT_STRING && underlying(rhs.type) == VT_STRING) {
            lhs = concatenate_strings(p, lhs, rhs, tok.line);
        } else if (tok.kind == '-' && indexed_pointer_target(lhs.type) && indexed_pointer_target(rhs.type)) {
            lhs = pointer_distance(p, lhs, rhs, tok.line);
        } else if (tok.kind == '+' && integer_width(lhs.type) && indexed_pointer_target(rhs.type)) {
            lhs = offset_scalar_pointer(p, rhs, lhs, OP_ADD, tok.line);
        } else if ((tok.kind == '+' || tok.kind == '-') && indexed_pointer_target(lhs.type)) {
            lhs = offset_scalar_pointer(p, lhs, rhs, arith_op(tok.kind), tok.line);
        } else if (prec == 3) {
            if (underlying(lhs.type) == underlying(rhs.type) &&
                (underlying(lhs.type) == VT_STRING || underlying(lhs.type) == VT_BOOL))
                lhs.type = rhs.type = underlying(lhs.type);
            if (equality && enum_type(rhs.type) && enum_type(lhs_enum_target))
                lhs = enum_reference_value(p, lhs, lhs_enum_target);
            if (equality && enum_type(lhs.type)) {
                VType target = scalar_pointer_target(rhs.type);
                if (enum_type(target)) rhs = enum_reference_value(p, rhs, target);
            }
            if (lhs.reflected_enum && integer_width(rhs.type)) lhs.type = underlying(lhs.type);
            if (rhs.reflected_enum && integer_width(lhs.type)) rhs.type = underlying(rhs.type);
            if (enum_type(lhs.type) && enum_identity(lhs.type) == enum_identity(rhs.type)) rhs.type = lhs.type;
            if (lhs.type == VT_NONE || rhs.type == VT_NONE) {
                VValue option = lhs.type == VT_NONE ? rhs : lhs;
                if (tok.kind != V_EQ && tok.kind != V_NE)
                    cf_die(tok.line, "V: none can only be used in an equality comparison");
                if (option_type(option.type)) {
                    VValue tag = load_field(p, option, &sum_tag_field);
                    lhs = compare(p, comparison(tok.kind), tag, constant(p, VT_INT, 0));
                    uint32_t present = save_narrowing((VNarrowing){.address = option_address(option)}, tok.line);
                    if (tok.kind == V_NE) lhs.narrow_if_true = present;
                    else lhs.narrow_if_false = present;
                } else if (result_type(option.type)) {
                    VValue error = load_field(p, option, &result_error_field);
                    lhs = compare(p, tok.kind == V_EQ ? CC_NE : CC_EQ, error, constant(p, VT_ERROR, 0));
                } else if (underlying(option.type) == VT_ERROR) {
                    lhs = compare(p, comparison(tok.kind), error_tag(p, option), constant(p, VT_INT, 0));
                } else {
                    cf_die(tok.line, "V: none requires an option, result or IError for comparison");
                }
                continue;
            }
            if (tok.kind == V_EQ || tok.kind == V_NE) {
                /* A C literal compared to a byte contributes its first byte.
                 * Stored pointers still use ordinary address comparisons. */
                if (lhs.type == VT_C_STRING && integer_width(rhs.type) == 8 && g_cf.nodes[lhs.wire].op == OP_STR_ADDR)
                    lhs = load_field(p, lhs, &(VField){.type = rhs.type});
                if (rhs.type == VT_C_STRING && integer_width(lhs.type) == 8 && g_cf.nodes[rhs.wire].op == OP_STR_ADDR)
                    rhs = load_field(p, rhs, &(VField){.type = lhs.type});
                if (c_pointer(lhs.type) && is_int_zero(rhs)) rhs.type = VT_NIL;
                if (c_pointer(rhs.type) && is_int_zero(lhs)) lhs.type = VT_NIL;
            } else if (string_reference(lhs.type) && string_reference(rhs.type)) {
                uint16_t left = compare(p, CC_NE, lhs, constant(p, VT_POINTER, 0)).wire;
                uint16_t right = compare(p, CC_NE, rhs, constant(p, VT_POINTER, 0)).wire;
                guard_or_panic(p, op(p, OP_AND, left, right), "cannot order a nil string reference");
                lhs = read_string_reference(p, lhs, VT_STRING);
                rhs = read_string_reference(p, rhs, VT_STRING);
            }
            if (integer_width(lhs.type) && integer_width(rhs.type)) {
                lhs = compare_integers(p, comparison(tok.kind), lhs, rhs);
                continue;
            } else if (c_pointer(lhs.type) && c_pointer(rhs.type) && lhs.type != rhs.type) {
                lhs = coerce(p, VT_POINTER, lhs, tok.line, false);
                rhs = coerce(p, VT_POINTER, rhs, tok.line, false);
            }
            if (floating(lhs.type) || floating(rhs.type)) {
                VType type = numeric_width(lhs, rhs);
                lhs = coerce(p, type, lhs, tok.line, false);
                rhs = coerce(p, type, rhs, tok.line, false);
            }
            require_type(tok.line, lhs.type, rhs);
            if (lhs.type == VT_VOID || array_type(lhs.type) || record_type(lhs.type) ||
                ((lhs.type == VT_BOOL || c_pointer(lhs.type)) && tok.kind != V_EQ && tok.kind != V_NE))
                cf_die(tok.line, "V: unsupported comparison of %s", type_name(lhs.type));
            lhs = compare(p, comparison(tok.kind), lhs, rhs);
        } else {
            if ((lhs.untyped_float || rhs.untyped_float) &&
                (tok.kind == '+' || tok.kind == '-' || tok.kind == '*' || tok.kind == '/')) {
                VStaticValue left = untyped_float_operand(lhs), right = untyped_float_operand(rhs);
                bool zero_divisor = tok.kind == '/' &&
                    (right.type == VT_F64 ? right.value.real == 0 : right.value.integer == 0);
                if (left.type && right.type && !zero_divisor) {
                    VStaticValue folded = fold_float(left, right, tok);
                    lhs = untyped_float_constant(p, folded.value.real);
                    continue;
                }
            }
            bool shift = tok.kind == V_SHL || tok.kind == V_SHR || tok.kind == V_USHR;
            if (lhs.untyped_integer && rhs.untyped_integer && lhs.type == VT_INT && rhs.type == VT_INT &&
                !shift && g_cf.nodes[lhs.wire].op == OP_CONST && g_cf.nodes[rhs.wire].op == OP_CONST) {
                VStaticValue a = {.type = VT_INT, .value.integer = g_cf.consts[g_cf.nodes[lhs.wire].imm]};
                VStaticValue b = {.type = VT_INT, .value.integer = g_cf.consts[g_cf.nodes[rhs.wire].imm]};
                if (b.value.integer || (tok.kind != '/' && tok.kind != '%')) {
                    lhs = constant(p, VT_INT, fold_integer(a, b, tok).value.integer);
                    lhs.untyped_integer = true;
                    continue;
                }
            }
            VType type = lhs.type == array_flags_type || (shift && integer_width(lhs.type))
                ? lhs.type : numeric_width(lhs, rhs);
            if (translated_file(p) && narrow_integer(type)) type = VT_INT;
            bool mixed_word = integer_width(lhs.type) && integer_width(rhs.type) &&
                              (lhs.type == VT_USIZE || rhs.type == VT_USIZE);
            lhs = coerce(p, type, lhs, tok.line, mixed_word || (unsigned_word(type) && integer_width(lhs.type)));
            if (!shift || !integer_width(rhs.type))
                rhs = coerce(p, type, rhs, tok.line, mixed_word || (unsigned_word(type) && integer_width(rhs.type)));
            lhs = numeric_op(p, arith_op(tok.kind), lhs, rhs, tok.line);
        }
    }
    p->depth--;
    return lhs;
}

static const char *sort_comparison(VLexer lex, int at) {
    while (lex.token.kind == '(') {
        VLexer after = lex;
        if (!v_skip_group(&after, '(') || after.token.kind != ')') break;
        v_advance(&lex);
    }
    const char *comparison = NULL;
    while (lex.token.kind && lex.token.kind != ')') {
        int kind = lex.token.kind;
        if (kind == '(' || kind == '[' || kind == '{') {
            if (!v_skip_group(&lex, kind)) cf_die(at, "V: unterminated sort expression");
            continue;
        }
        int prec = precedence(kind);
        if (prec && prec <= 3) {
            if (comparison || (kind != '<' && kind != '>'))
                cf_die(at, "V: sort requires a '<' or '>' comparison");
            comparison = lex.token.text.ptr;
        }
        v_advance(&lex);
    }
    if (!comparison) cf_die(at, "V: sort requires a '<' or '>' comparison");
    return comparison;
}

static VValue sort_before(VParser *p, VValue a, VValue b, int at) {
    if (!take(p, ')')) {
        /* Track reads of these bindings, not identically named parameters
         * in a nested comparator or lambda. */
        VSortOrder order = {.comparison = sort_comparison(p->lex, at)};
        VSortOrder *outer = p->sort_order;
        int saved = p->local;
        p->local = -1;
        store_local(p, (VToken){CF_STR_LIT("a"), V_NAME, at}, false, a);
        order.a = p->local;
        store_local(p, (VToken){CF_STR_LIT("b"), V_NAME, at}, false, b);
        order.b = p->local;
        p->sort_order = &order;
        VValue ordered = expression(p, 1);
        p->sort_order = outer;
        expect(p, ')', "')' after sort comparison");
        require_type(at, VT_BOOL, ordered);
        if (!order.operands[0] || !order.operands[1] || (order.operands[0] & order.operands[1]))
            cf_die(at, "V: sort must compare 'a' and 'b'");
        p->local = saved;
        return ordered;
    }
    VToken less = {CF_STR_LIT("<"), '<', at};
    int method = find_comparison_method(p, a, less);
    if (method >= 0) return lower_record_comparison(p, method, less, a, b);
    VType type = underlying(a.type);
    if (type != VT_STRING && !integer_width(type) && !floating(type))
        cf_die(at, "V: sorting '%s' requires a comparison", type_name(a.type));
    VValue ordered = compare(p, CC_LT, a, b);
    if (floating(type)) {
        VValue a_nan = compare(p, CC_NE, a, a), b_nan = compare(p, CC_NE, b, b);
        uint16_t finite_first = op(p, OP_AND, op(p, OP_LNOT, a_nan.wire, WIRE_NONE), b_nan.wire);
        ordered.wire = op(p, OP_OR, ordered.wire, finite_first);
    }
    return ordered;
}

static VValue sort_lambda_before(VParser *p, const VToken names[2], VValue a, VValue b, bool with_compare, int at) {
    int saved = p->local;
    /* Lambda parameters may shadow locals while the body can still read captures. */
    VValue values[] = {a, b};
    for (unsigned i = 0; i < 2; i++) {
        if (cf_str_eq(names[i].text, CF_STR_LIT("_"))) continue;
        uint16_t slot = typed_slot(p, values[i].type);
        p->locals[slot] = (VLocal){.name = names[i].text, .type = values[i].type, .previous = p->local,
                                   .sort_reference = with_compare};
        p->local = slot;
        if (underlying(values[i].type) == VT_STRING) init_string_local(p, slot, values[i]);
        else write_slot(p, slot, values[i]);
    }
    VType result = with_compare ? VT_INT : VT_BOOL;
    VValue order = typed_expression(p, 1, result);
    expect(p, ')', "')' after the array comparator lambda");
    require_type(at, result, order);
    p->local = saved;
    return with_compare ? compare(p, CC_LT, order, constant(p, VT_INT, 0)) : order;
}

static VValue sort_run_end(VParser *p, VValue start, VValue width, VValue count) {
    VValue end = int_op(p, OP_ADD, start, width);
    VValue in_range = compare(p, CC_LT, end, count);
    end.wire = emit(p, OP_MUX, FLAG_PURE, 0, end.wire, count.wire, in_range.wire, 0);
    return end;
}

static VValue sort_array(VParser *p, VValue array, bool with_compare, bool copy, int at) {
    if (!copy && !array.writable) cf_die(at, "V: sort requires a mutable array");
    VType element = array_of(array.type).element;
    VValue callback = {0};
    VType parameters[2];
    VToken names[2];
    bool lambda = take(p, '|');
    if (lambda) {
        names[0] = expect(p, V_NAME, "the first comparator parameter");
        expect(p, ',', "',' between comparator parameters");
        names[1] = expect(p, V_NAME, "the second comparator parameter");
        expect(p, '|', "'|' after comparator parameters");
        if (cf_str_eq(names[0].text, names[1].text) && !cf_str_eq(names[0].text, CF_STR_LIT("_")))
            cf_die(at, "V: duplicate comparator parameter '%.*s'", CF_STR_FMT(names[0].text));
        if (with_compare) parameters[0] = parameters[1] = typed_pointer_tag(element, 1, at);
    } else if (with_compare) {
        callback = expression(p, 1);
        expect(p, ')', "')' after the array comparator");
        if (!callback_type(callback.type)) cf_die(at, "V: sort_with_compare requires a function");
        const VCallback *signature = callback_of(callback.type);
        if (signature->count != 2 || signature->result != VT_INT || signature->variadic)
            cf_die(at, "V: sort_with_compare requires two element references and an int result");
        for (unsigned i = 0; i < 2; i++) {
            parameters[i] = signature->params[i];
            if (parameter_bit(signature->mutable_params, i)) {
                /* A mut pointer parameter receives the array slot itself. */
                if (!pointer_type(element) || parameters[i] != element)
                    cf_die(at, "V: mutable comparator parameter must match a pointer element");
                parameters[i] = VT_POINTER;
                continue;
            }
            if (underlying(parameters[i]) != VT_POINTER &&
                underlying(single_pointer_target(parameters[i])) != underlying(element))
                cf_die(at, "V: sort_with_compare requires references to '%s'", type_name(element));
        }
    }
    if (copy) {
        array = copy_array_value(p, array, p->array_scope, V_RECORD_CLONE);
        if (array_of(array.type).length) array.type = array_tag(element, 0, at);
        p->array_scope_used = true;
        array.writable = true;
    }
    VValue length = array_length(p, array), count = length;
    count.type = VT_I64;
    VValue one = constant(p, VT_I64, 1), zero = constant(p, VT_I64, 0);
    uint32_t pass = label(p), run = label(p), merge = label(p), copy_back = label(p), done = label(p);
    branch(p, OP_BRNZ, compare(p, CC_LE, count, one).wire, done);
    VValue scratch = allocate_array(p, array.type, length, length, p->array_scope);
    p->array_scope_used = true;
    uint16_t width_slot = typed_slot(p, VT_I64), out_slot = typed_slot(p, VT_I64);
    uint16_t left_slot = typed_slot(p, VT_I64), right_slot = typed_slot(p, VT_I64);
    uint16_t selected = typed_slot(p, VT_I64);
    write_slot(p, width_slot, one);
    mark(p, pass);
    VValue width = read_slot(p, VT_I64, width_slot);
    write_slot(p, out_slot, zero);
    mark(p, run);
    VValue start = read_slot(p, VT_I64, out_slot);
    branch(p, OP_BRNZ, compare(p, CC_GE, start, count).wire, copy_back);
    VValue middle = sort_run_end(p, start, width, count);
    VValue end = sort_run_end(p, middle, width, count);
    write_slot(p, left_slot, start);
    write_slot(p, right_slot, middle);

    /* Merge adjacent runs. Choose the left run when their elements tie. */
    mark(p, merge);
    VValue out = read_slot(p, VT_I64, out_slot);
    branch(p, OP_BRNZ, compare(p, CC_GE, out, end).wire, run);
    VValue left = read_slot(p, VT_I64, left_slot), right = read_slot(p, VT_I64, right_slot);
    uint32_t use_left = label(p), use_right = label(p), store = label(p);
    branch(p, OP_BRNZ, compare(p, CC_EQ, left, middle).wire, use_right);
    branch(p, OP_BRNZ, compare(p, CC_EQ, right, end).wire, use_left);
    VValue before;
    if (with_compare) {
        VValue a = element_address(p, array, right), b = element_address(p, array, left);
        a.type = parameters[0];
        b.type = parameters[1];
        if (lambda) {
            before = sort_lambda_before(p, names, a, b, true, at);
        } else {
            VValue arguments[] = {a, b};
            VValue order = invoke_v_callback(p, callback, VT_INT, arguments, 2);
            before = compare(p, CC_LT, order, constant(p, VT_INT, 0));
        }
    } else {
        VValue a = load_element(p, array, right), b = load_element(p, array, left);
        before = lambda ? sort_lambda_before(p, names, a, b, false, at) : sort_before(p, a, b, at);
    }
    branch(p, OP_BRNZ, before.wire, use_right);
    mark(p, use_left);
    write_slot(p, selected, left);
    write_slot(p, left_slot, int_op(p, OP_ADD, left, one));
    jump(p, store);
    mark(p, use_right);
    write_slot(p, selected, right);
    write_slot(p, right_slot, int_op(p, OP_ADD, right, one));
    mark(p, store);
    VValue item = load_element(p, array, read_slot(p, VT_I64, selected));
    store_field(p, element_address(p, scratch, out), &(VField){.type = element}, item);
    write_slot(p, out_slot, int_op(p, OP_ADD, out, one));
    jump(p, merge);

    mark(p, copy_back);
    VValue stride = constant(p, VT_USIZE, element_stride(element));
    VValue args[] = {
        {.type = VT_POINTER, .wire = array_data(p, array)},
        {.type = VT_POINTER, .wire = array_data(p, scratch)},
        {.type = VT_USIZE, .wire = op(p, OP_MUL, count.wire, stride.wire)},
    };
    native_call(p, "memcpy", VT_POINTER, args, 3, 3);
    VValue next = int_op(p, OP_ADD, width, width);
    write_slot(p, width_slot, next);
    branch(p, OP_BRNZ, compare(p, CC_LT, next, count).wire, pass);
    mark(p, done);
    return copy ? array : (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static bool assignment_path(VLexer *lex) {
    while (lex->token.kind == '.' || lex->token.kind == '[' || lex->token.kind == '?' || lex->token.kind == '#') {
        if (lex->token.kind == '#') {
            v_advance(lex);
            if (lex->token.kind != '[') return false;
        }
        if (lex->token.kind == '?') {
            v_advance(lex);
            if (lex->token.kind != '.' && lex->token.kind != '[') return false;
        } else if (lex->token.kind == '.') {
            v_advance(lex);
            if (lex->token.kind == '$') {
                v_advance(lex);
                if (lex->token.kind != '(' || !v_skip_group(lex, '(')) return false;
            } else {
                if (!word_token(lex->token)) return false;
                v_advance(lex);
            }
        } else if (!v_skip_group(lex, '[')) return false;
    }
    return true;
}

static VType local_or_global_type(const VParser *p, VToken name) {
    int local = find_local(p, name.text);
    const VGlobal *global = local < 0 ? visible_global(p, name.text) : NULL;
    return local >= 0 ? p->locals[local].type : global ? global->type : VT_VOID;
}

static bool slice_path(VLexer path) {
    v_advance(&path);
    while (path.token.kind && path.token.kind != ']') {
        int kind = path.token.kind;
        if (kind == V_RANGE) return true;
        if (kind == '(' || kind == '[' || kind == '{') {
            if (!v_skip_group(&path, kind)) return false;
        } else {
            v_advance(&path);
        }
    }
    return false;
}

static VType path_value_type(VParser *p, VType type, VLexer *path, bool read) {
    /* Resolve the type without evaluating any index expressions. */
    bool indexed = false;
    while (path->token.kind == '.' || path->token.kind == '[' || (!read && (path->token.kind == '?' || path->token.kind == '#'))) {
        if (path->token.kind == '#') v_advance(path);
        if (path->token.kind == '?') {
            if (!option_type(type)) return VT_VOID;
            type = record_of(type)->fields[0].type;
            v_advance(path);
        } else if (path->token.kind == '[') {
            VType array = array_pointer_target(type);
            if (read && array) type = array;
            VType map = map_pointer_target(type);
            if (map) type = map;
            if (map_type(type)) {
                if (!read) break;
                type = array_of(record_of(type)->fields[1].type).element;
                if (!v_skip_group(path, '[')) return VT_VOID;
                continue;
            }
            VType element = array_type(type) ? array_of(type).element : indexed_pointer_target(type);
            if (array_type(type) && slice_path(*path)) {
                element = array_of(type).length ? array_tag(element, 0, path->token.line) : underlying(type);
            } else if (read && underlying(type) == VT_STRING) {
                element = slice_path(*path) ? VT_STRING : VT_BYTE;
            }
            if (!element || !v_skip_group(path, '[')) return VT_VOID;
            type = element;
            indexed = true;
        } else {
            VLexer after = *path;
            v_advance(&after);
            VToken member = after.token;
            if (member.kind == '$') member = reflected_selector(p, &after, NULL);
            else v_advance(&after);
            if (!member.kind) break;
            if (after.token.kind == '(' || (read && type_application_followed_by(after, '('))) break;
            VField field;
            if (option_type(type)) type = record_of(type)->fields[0].type;
            type = method_receiver_type(type);
            if (record_type(type) && record_of(type)->generic && !record_of(type)->laying_out)
                layout_record(p, record_of(type));
            VType target = single_pointer_target(type);
            if (read && cf_str_eq(member.text, CF_STR_LIT("len")) &&
                (array_type(type) || array_type(target) || map_type(type) ||
                 underlying(type) == VT_STRING || underlying(target) == VT_STRING)) {
                type = VT_INT;
            } else if (read && (array_type(type) || array_type(target)) &&
                       select_field(record_of(VT_ARRAY_VIEW), member, &field)) {
                type = field.type;
            } else if (array_type(type) && cf_str_eq(member.text, CF_STR_LIT("flags"))) {
                type = array_flags_type;
            } else {
                bool uniform = true;
                if (sum_type(type)) {
                    if (!common_sum_field(record_of(type), member, &field, &uniform, 0) &&
                        (!indexed || unique_sum_field(record_of(type), member, &field) < 0)) return VT_VOID;
                } else if (!record_type(type) || !select_field(record_of(type), member, &field)) {
                    return VT_VOID;
                }
                type = field.type;
            }
            indexed = false;
            *path = after;
        }
    }
    return type;
}

static VType path_root_type(const VParser *p, VToken name, const VLexer *path) {
    VType type = local_or_global_type(p, name);
    if (p->narrowing && option_type(type) && (path->token.kind == '[' || path->token.kind == V_SHL)) {
        int local = find_local(p, name.text);
        if (local >= 0 && find_local_narrowing(p->narrowing, local, 0, false)) return record_of(type)->fields[0].type;
    }
    if (path->token.kind == '.' && p->narrowing && interface_type(method_receiver_type(type))) {
        int local = find_local(p, name.text);
        VType narrowed = local < 0 ? VT_VOID : narrowed_local_type(p->narrowing, local);
        if (narrowed) return narrowed;
    }
    return type;
}

static VType assignment_target_type(VParser *p, VToken name, VLexer *path) {
    return path_value_type(p, path_root_type(p, name, path), path, false);
}

static bool array_append_start(VParser *p) {
    if (kind(p) != V_NAME) return false;
    VLexer after = p->lex;
    v_advance(&after);
    if (after.token.kind != V_SHL && after.token.kind != '.' && after.token.kind != '[' && after.token.kind != '?') return false;
    if (after.token.kind != V_SHL && find_local(p, token(p).text) < 0) {
        const VGlobal *global = visible_global(p, token(p).text);
        if (!global || !record_type(global->type) || after.token.kind != '.') return false;
    }
    VType type = path_value_type(p, path_root_type(p, token(p), &after), &after, true);
    if (after.token.kind == '?' && option_type(type)) {
        type = record_of(type)->fields[0].type;
        v_advance(&after);
    }
    return after.token.kind == V_SHL && (array_type(type) || array_pointer_target(type));
}

/* Locate the selector after an expression yielding a record reference.
 * A grouped dereference writes through the pointer instead of reading a copy. */
static bool reference_field_root(VLexer *lex) {
    VLexer after = *lex;
    if (after.token.kind == '(') {
        v_advance(&after);
        if (after.token.kind != '*') return false;
        after = *lex;
        if (!v_skip_group(&after, '(')) return false;
    } else if (after.token.kind == V_NAME) {
        v_advance(&after);
        if (!assignment_path(&after)) return false;
        if (after.token.kind == '(') {
            if (!v_skip_group(&after, '(')) return false;
        } else if (after.token.kind == V_OR_BLOCK) {
            v_advance(&after);
            if (after.token.kind != '{' || !v_skip_group(&after, '{')) return false;
        } else return false;
    } else return false;
    if (after.token.kind != '.') return false;
    *lex = after;
    return true;
}

static bool assignment_start(VParser *p) {
    if (kind(p) == V_MUT || shared_modifier(p) || array_append_start(p)) return true;
    VLexer after = p->lex;
    if (kind(p) == '*') {
        do v_advance(&after); while (after.token.kind == '*');
        if (after.token.kind == V_NAME) v_advance(&after);
        else if (after.token.kind != '(') return false;
        if (after.token.kind == '?') {
            v_advance(&after);
            if (after.token.kind == '=') return true;
        }
        while (assignment_path(&after)) {
            if (after.token.kind != '(')
                return after.token.kind == '=' || (after.token.kind >= V_ADD_ASSIGN && after.token.kind <= V_USHR_ASSIGN);
            if (!v_skip_group(&after, '(')) break;
        }
        return false;
    }
    if (!reference_field_root(&after)) {
        if (kind(p) != V_NAME) return false;
        v_advance(&after);
    }
    if (!assignment_path(&after)) return false;
    if (after.token.kind == ',') {
        do {
            v_advance(&after);
            if (after.token.kind == V_MUT) v_advance(&after);
            if (after.token.kind != V_NAME) return false;
            v_advance(&after);
            if (!assignment_path(&after)) return false;
        } while (after.token.kind == ',');
        return after.token.kind == V_DECLARE || after.token.kind == '=';
    }
    int next = after.token.kind;
    return next == V_DECLARE || next == '=' || next == V_INC || next == V_DEC ||
           (next >= V_ADD_ASSIGN && next <= V_USHR_ASSIGN);
}

#include "array_lowering.inc"

static VValue map_allocation_owner(VParser *p, VValue map) {
    VValue owner = load_field(p, map, &map_owner_field);
    /* Maps can borrow storage owned by a caller or the whole application. */
    owner.shared_owner = true;
    return owner;
}

static VValue reserve_map_entries(VParser *p, VValue map, int at) {
    if (!map.writable) cf_die(at, "V: reserve requires a mutable map");
    VValue requested = coerce(p, TY_U32, typed_expression(p, 1, TY_U32), at, false);
    expect(p, ')', "')' after map capacity");
    guard_or_panic(p, compare(p, CC_LE, requested, constant(p, TY_U32, INT32_MAX)).wire,
                   "map capacity is too large");
    VValue capacity = coerce(p, VT_INT, requested, at, true);
    const VRecord *record = record_of(map.type);
    VValue keys = load_field(p, map, &record->fields[0]);
    uint32_t done = label(p);
    branch(p, OP_BRNZ, compare(p, CC_LE, capacity, array_capacity(p, keys)).wire, done);
    VValue values = load_field(p, map, &record->fields[1]);
    VValue length = array_length(p, keys);
    VValue owner = map_allocation_owner(p, map);
    VValue flags = constant(p, array_flags_type, 0);
    replace_array_storage(p, keys, length, capacity, owner, flags);
    replace_array_storage(p, values, length, capacity, owner, flags);
    mark(p, done);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static void insert_map_entry(VParser *p, VValue keys, VValue values, VValue owner,
                             VValue key, VValue value) {
    VValue length = array_length(p, keys), capacity = array_capacity(p, keys);
    VValue limit = constant(p, VT_INT, INT32_MAX);
    guard_or_panic(p, compare(p, CC_LT, length, limit).wire, "map is too large");
    uint32_t insert = label(p);
    branch(p, OP_BRNZ, compare(p, CC_LT, length, capacity).wire, insert);
    VValue growth = grown_array_capacity(p, capacity);
    VValue flags = constant(p, array_flags_type, 0);
    replace_array_storage(p, keys, length, growth, owner, flags);
    replace_array_storage(p, values, length, growth, owner, flags);
    mark(p, insert);
    if (array_type(key.type)) key = copy_array_value(p, key, owner, V_RECORD_CLONE);
    /* A sized view such as substr_unsafe can end before the backing
     * string's terminator. Map keys must own the selected bytes. */
    if (underlying(key.type) == VT_STRING && key.string_size && g_cf.nodes[key.wire].op != OP_STR_ADDR)
        key = clone_string(p, key, line(p));
    store_field(p, element_address(p, keys, length), &(VField){.type = key.type}, key);
    store_field(p, element_address(p, values, length), &(VField){.type = value.type}, value);
    VValue next = int_op(p, OP_ADD, length, constant(p, VT_INT, 1));
    const VField array_len = {.type = VT_INT, .offset = V_ARRAY_LENGTH};
    store_field(p, keys, &array_len, next);
    store_field(p, values, &array_len, next);
}

static void set_map_entry(VParser *p, VValue map, VValue key, VValue value) {
    /* A compile-time field loop may repeat the full lookup, growth and
     * insertion sequence dozens of times in a single function. */
    if (p->comptime_field && underlying(key.type) == VT_STRING && !key.string_size) {
        uint16_t id = record_helper(map.type, V_MAP_SET, line(p));
        call(p, OP_CORE_CALL, id, VT_VOID, (VValue[]){map, key, value}, 3, 3);
        return;
    }
    const VRecord *record = record_of(map.type);
    VType value_type = array_of(record->fields[1].type).element;
    VValue owner = map_allocation_owner(p, map);
    if (borrows_array(value_type)) value = transfer_array_value(p, value, owner);
    VValue keys = load_field(p, map, &record->fields[0]);
    VValue values = load_field(p, map, &record->fields[1]);
    VValue index = map_key_index(p, key, keys);
    uint32_t replace = label(p), done = label(p);
    branch(p, OP_BRNZ, compare(p, CC_GE, index, constant(p, VT_INT, 0)).wire, replace);
    insert_map_entry(p, keys, values, owner, key, value);
    jump(p, done);
    mark(p, replace);
    if (array_type(value_type) && array_of(value_type).length) {
        VValue row = load_element(p, values, index);
        VValue data = {.type = VT_POINTER, .wire = array_data(p, row)};
        store_field(p, data, &(VField){.type = value_type, .inline_array = true}, value);
    } else {
        VValue address = element_address(p, values, index);
        store_field(p, address, &(VField){.type = value_type}, value);
    }
    mark(p, done);
}

static VValue map_entry_address(VParser *p, VValue map, VValue key, bool insert) {
    const VRecord *record = record_of(map.type);
    VType type = array_of(record->fields[1].type).element;
    VValue keys = load_field(p, map, &record->fields[0]);
    VValue index = map_key_index(p, key, keys);
    VValue owner = map_allocation_owner(p, map);
    uint16_t entry = typed_slot(p, VT_INT), address = typed_slot(p, VT_POINTER);
    write_slot(p, entry, index);
    uint32_t found = label(p), done = insert ? found : label(p);
    branch(p, OP_BRNZ, compare(p, CC_GE, index, constant(p, VT_INT, 0)).wire, found);
    VValue initial = default_value(p, type);
    if (insert) {
        write_slot(p, entry, array_length(p, keys));
        if (borrows_array(type) && !(array_type(type) && !array_of(type).length))
            initial = transfer_array_value(p, initial, owner);
        VValue values = load_field(p, map, &record->fields[1]);
        insert_map_entry(p, keys, values, owner, key, initial);
    } else {
        VValue storage = initial;
        if (!record_type(type)) {
            CType abi = abi_type(type);
            storage = stack_value(p, VT_POINTER, reserve_stack(p, cf_type_size(abi), cf_type_align(abi)));
            store_field(p, storage, &(VField){.type = type}, initial);
        }
        write_slot(p, address, storage);
        jump(p, done);
    }
    mark(p, found);
    VValue values = load_field(p, map, &record->fields[1]);
    write_slot(p, address, element_address(p, values, read_slot(p, VT_INT, entry)));
    if (!insert) mark(p, done);
    VValue result = read_slot(p, VT_POINTER, address);
    result.element_owner = owner.wire + 1;
    result.writable = true;
    return result;
}

static VValue move_map(VParser *p, VValue map, int at) {
    if (!map.writable) cf_die(at, "V: move requires a mutable map");
    const VRecord *record = record_of(map.type);
    VValue result = new_record(p, map.type);
    copy_record(p, result, map);
    /* A field or a mutable parameter may outlive this frame. Keep the
     * replacement headers in the same allocation scope as the source. */
    VValue owner = map_allocation_owner(p, map);
    for (unsigned i = 0; i < 2; i++) {
        const VField *field = &record->fields[i];
        store_field(p, map, field, new_array_binding(p, empty_array(p, field->type), owner));
    }
    return result;
}

static VValue remove_map_entries(VParser *p, VValue map, VToken method, bool clear) {
    if (!map.writable) cf_die(method.line, "V: %.*s requires a mutable map", CF_STR_FMT(method.text));
    const VRecord *record = record_of(map.type);
    VValue key = {0};
    if (!clear) {
        VType type = array_of(record->fields[0].type).element;
        key = coerce(p, type, typed_expression(p, 1, type), method.line, false);
    }
    expect(p, ')', "')' after map method arguments");
    VValue keys = load_field(p, map, &record->fields[0]);
    VValue length = array_length(p, keys), zero = constant(p, VT_INT, 0);
    VValue index = clear ? zero : map_key_index(p, key, keys);
    VValue count = clear ? length : constant(p, VT_INT, 1);
    uint16_t skip = clear ? length.wire : compare(p, CC_LT, index, zero).wire;
    uint32_t done = label(p);
    branch(p, clear ? OP_BRZ : OP_BRNZ, skip, done);
    VValue values = load_field(p, map, &record->fields[1]);
    erase_array_items(p, keys, index, count, length);
    erase_array_items(p, values, index, count, length);
    mark(p, done);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static bool equal_literal_map_keys(VValue a, VValue b) {
    int op = underlying(a.type) == VT_STRING ? OP_STR_ADDR : OP_CONST;
    const Node *left = &g_cf.nodes[a.wire], *right = &g_cf.nodes[b.wire];
    if (left->op != op || right->op != op) return false;
    if (op == OP_STR_ADDR) return !literal_order(left->imm, right->imm);
    return g_cf.consts[left->imm] == g_cf.consts[right->imm];
}

static VValue map_literal(VParser *p, VType expected) {
    int at = expect(p, '{', "'{' before map entries").line;
    if (take(p, '}')) {
        if (!expected) cf_die(at, "V: an empty map literal needs a known type");
        return default_value(p, expected);
    }
    VValue updated = {0};
    if (take(p, V_INCLUSIVE)) {
        int entry = line(p);
        VValue source = expression(p, 1);
        if (!map_type(source.type)) cf_die(entry, "V: expected a map after '...'");
        if (expected) source = coerce(p, expected, source, entry, false);
        else expected = source.type;
        updated = copy_array_value(p, source, p->array_scope, V_RECORD_CLONE);
        p->array_scope_used = true;
        updated.writable = true;
        if (!take(p, ',') && kind(p) != '}' && line(p) == entry)
            cf_die(line(p), "V: expected ',' or '}' after map base value");
        if (take(p, '}')) return updated;
    }
    const VRecord *target = expected ? record_of(expected) : NULL;
    VType key = target ? array_of(target->fields[0].type).element : VT_VOID;
    VType value = target ? array_of(target->fields[1].type).element : VT_VOID;
    size_t base = array_items.count;
    bool static_keys = true;
    enter(p);
    do {
        int entry = line(p);
        VValue item = typed_expression(p, 1, key);
        if (!item.type || item.wire == WIRE_NONE) cf_die(entry, "V: expected a map key value");
        if (!key) key = item.type;
        collect_array_item(p, item, key, entry);
        item = snapshot_fixed_array(p, array_items.data[array_items.count - 1]);
        array_items.data[array_items.count - 1] = item;
        int key_op = g_cf.nodes[item.wire].op;
        static_keys &= key_op == OP_CONST || key_op == OP_STR_ADDR;
        for (size_t i = base; i + 1 < array_items.count; i += 2)
            if (equal_literal_map_keys(array_items.data[i], item)) cf_die(entry, "V: duplicate key in map literal");
        expect(p, ':', "':' after map key");
        item = typed_expression(p, 1, value);
        if (!value) value = item.type;
        if (!value || item.terminates) cf_die(entry, "V: expected a map entry value");
        collect_array_item(p, item, value, entry);
        if (!take(p, ',') && kind(p) != '}' && line(p) == entry)
            cf_die(line(p), "V: expected ',' or '}' after map entry");
    } while (!take(p, '}'));
    p->depth--;
    size_t count = (array_items.count - base) / 2;
    if (count > INT32_MAX) cf_die(at, "V: map literal is too large");
    VType type = expected ? expected : map_tag(key, value, at);
    VValue map = updated, keys = {0}, values = {0};
    if (updated.type) {
        static_keys = false;
    } else {
        map = new_record(p, type);
        const VRecord *record = record_of(type);
        VValue capacity = constant(p, VT_INT, (int64_t)count);
        VValue length = static_keys ? capacity : constant(p, VT_INT, 0);
        keys = allocate_array(p, record->fields[0].type, length, capacity, p->array_scope);
        values = allocate_array(p, record->fields[1].type, length, capacity, p->array_scope);
        store_field(p, map, &record->fields[0], keys);
        store_field(p, map, &record->fields[1], values);
        set_local_map_owner(p, map);
    }
    for (uint32_t i = 0; i < count; i++) {
        VValue k = array_items.data[base + 2 * i], v = array_items.data[base + 2 * i + 1];
        if (static_keys) {
            store_array_literal_element(p, keys, i, k);
            store_array_literal_element(p, values, i, v);
        } else {
            set_map_entry(p, map, k, v);
        }
    }
    array_items.count = base;
    return map;
}

static VValue updated_value(VParser *p, VValue before, VValue value, uint8_t arithmetic, int at) {
    if (arithmetic == V_OP_LOGICAL_AND || arithmetic == V_OP_LOGICAL_OR) {
        /* Unlike boolean expressions, compound assignments evaluate both operands. */
        if (underlying(before.type) != VT_BOOL || underlying(value.type) != VT_BOOL)
            cf_die(at, "V: logical assignment requires boolean operands");
        uint8_t code = arithmetic == V_OP_LOGICAL_AND ? OP_AND : OP_OR;
        return (VValue){.type = before.type, .wire = op(p, code, before.wire, value.wire)};
    }
    if (int128_type(before.type) && (int128_type(value.type) || integer_width(numeric_base(value.type)))) {
        VValue result = int128_binary(p, arithmetic, before, value, at);
        result.type = before.type;
        return result;
    }
    VValue overloaded = arithmetic_method(p, before, value, arithmetic, at);
    if (overloaded.type) return coerce(p, before.type, overloaded, at, false);
    if (indexed_pointer_target(before.type)) return offset_scalar_pointer(p, before, value, arithmetic, at);
    if (flag_enum_type(before.type) && flag_bit_operation(arithmetic)) {
        value = coerce(p, before.type, value, at, false);
        return (VValue){.type = before.type, .wire = op(p, arithmetic, before.wire, value.wire)};
    }
    if (arithmetic == OP_ADD && underlying(before.type) == VT_STRING && underlying(value.type) == VT_STRING) {
        VValue result = concatenate_strings(p, before, value, at);
        result.type = before.type;
        return result;
    }
    VType type = before.type;
    before.type = numeric_base(before.type);
    value.type = numeric_base(value.type);
    bool shift = arithmetic == OP_SHL || arithmetic == OP_ASR || arithmetic == OP_LSR;
    if (!shift || !integer_width(before.type) || !integer_width(value.type)) {
        bool mask = before.type == VT_USIZE && flag_bit_operation(arithmetic);
        value = coerce(p, before.type, value, at, (unsigned_word(before.type) || mask) && integer_width(value.type));
        if (!floating(value.type) && !integer_width(value.type) && value.type != array_flags_type)
            require_type(at, VT_INT, value);
    }
    VValue result = numeric_op(p, arithmetic, before, value, at);
    result.type = type;
    if (arithmetic == OP_LSR && !unsigned_integer(before.type)) result = normalize_register(p, result);
    return result;
}

static VValue array_append_item(VParser *p, VType type, int at);
static void extend_array_binding(VParser *p, VValue binding, VValue item, VValue owner, bool prepend, int at);

typedef struct {
    VToken member;
    VValue index;
    const VField *reflected;
    VType type;
} VMapPathPart;

static void update_map_path(VParser *p, VValue base, VValue key, VLexer rhs, VToken oper, uint8_t arithmetic) {
    const VRecord *record = record_of(base.type);
    VType type = array_of(record->fields[1].type).element;
    VMapPathPart parts[V_MAX_DEPTH] = {{.index = snapshot_fixed_array(p, key), .type = type}};
    unsigned count = 1;
    while (token(p).text.ptr != oper.text.ptr) {
        if (take(p, ')')) continue;
        if (count == V_MAX_DEPTH) cf_die(oper.line, "V: map assignment path is too deep");
        VMapPathPart *part = &parts[count];
        int at = line(p);
        if (take(p, '.')) {
            part->member = field_selector(p, "an assigned field name", &part->reflected);
            VType receiver = option_type(type) ? record_of(type)->fields[0].type : type;
            receiver = method_receiver_type(receiver);
            VField field;
            bool uniform = true;
            bool selected = sum_type(receiver)
                ? common_sum_field(record_of(receiver), part->member, &field, &uniform, 0)
                : record_type(receiver) && select_field(record_of(receiver), part->member, &field);
            if (!selected)
                cf_die(at, "V: invalid field in map assignment path");
            type = field.type;
        } else {
            expect(p, '[', "'[' in map assignment path");
            if (map_type(type)) {
                const VRecord *map = record_of(type);
                VType index_type = array_of(map->fields[0].type).element;
                VValue key = coerce(p, index_type, typed_expression(p, 1, index_type), at, false);
                part->index = snapshot_fixed_array(p, key);
                type = array_of(map->fields[1].type).element;
            } else if (array_type(type)) {
                part->index = subscript_expression(p, at);
                type = array_of(type).element;
            } else {
                cf_die(at, "V: indexed map assignment requires a map or array");
            }
            expect(p, ']', "']' after index");
        }
        part->type = type;
        count++;
    }
    p->lex = rhs;
    bool append = oper.kind == V_SHL;
    VValue value;
    if (append) value = array_append_item(p, type, oper.line);
    else if (oper.kind == V_INC || oper.kind == V_DEC) value = constant(p, VT_INT, 1);
    else value = typed_expression(p, 1, type);

    /* A key or the right operand can grow or clear a map. Resolve the
     * destination against the live storage once those expressions have run. */
    VValue owner = {0};
    VField field;
    for (unsigned i = 0; i < count; i++) {
        const VMapPathPart *part = &parts[i];
        bool last = i + 1 == count;
        if (part->member.kind) {
            base = narrow_option_member(p, base);
            field = mutable_field(p, &base, part->member, part->reflected);
        } else if (map_type(base.type)) {
            if (!base.writable) cf_die(oper.line, "V: map assignment requires a mutable map");
            if (last && !append) {
                value = arithmetic ? updated_value(p, map_entry_value(p, base, part->index, false, oper.line),
                                                    value, arithmetic, oper.line)
                                   : coerce(p, type, value, oper.line, false);
                set_map_entry(p, base, part->index, value);
                return;
            }
            base = map_entry_address(p, base, part->index, true);
            owner = (VValue){.type = VT_POINTER, .wire = base.element_owner - 1, .shared_owner = true};
            field = (VField){.type = part->type, .mutable = true};
        } else {
            if (!array_type(base.type) || !base.writable)
                cf_die(oper.line, "V: indexed assignment requires a mutable array");
            check_index_bounds(p, base, part->index, oper.line);
            base = element_address(p, base, part->index);
            base.writable = true;
            field = (VField){.type = part->type, .mutable = true};
        }
        if (!last) base = load_field(p, base, &field);
    }

    if (append) {
        VValue address = record_at(p, base, VT_POINTER, field.offset);
        VValue binding;
        if (field.array_binding) {
            binding = record_at(p, address, field.type, 0);
            owner = array_binding_owner(p, binding);
        } else {
            address.element_owner = owner.wire + 1;
            binding = mutable_argument(p, load_field(p, address, &(VField){.type = field.type}));
        }
        extend_array_binding(p, binding, value, owner, false, oper.line);
        return;
    }
    if (arithmetic) {
        value = updated_value(p, load_field(p, base, &field), value, arithmetic, oper.line);
    } else {
        value = coerce(p, field.type, value, oper.line, false);
        if (field.array_binding) {
            replace_array_binding(p, record_at(p, base, field.type, field.offset), value);
            return;
        }
        if (map_type(field.type)) owner = map_allocation_owner(p, load_field(p, base, &field));
        if (borrows_array(field.type)) value = transfer_array_value(p, value, owner);
    }
    store_field(p, base, &field, value);
}

static void assign_indexed_map(VParser *p, VValue map, VLexer rhs, VToken oper, uint8_t arithmetic) {
    if (!map.writable) cf_die(oper.line, "V: map assignment requires a mutable map");
    const VRecord *record = record_of(map.type);
    VType key_type = array_of(record->fields[0].type).element;
    VType value_type = array_of(record->fields[1].type).element;
    expect(p, '[', "'[' before map key");
    VValue key = coerce(p, key_type, typed_expression(p, 1, key_type), oper.line, false);
    expect(p, ']', "']' after map key");
    if (token(p).text.ptr != oper.text.ptr || oper.kind == V_SHL) {
        update_map_path(p, map, key, rhs, oper, arithmetic);
        return;
    }
    key = snapshot_fixed_array(p, key);
    p->lex = rhs;
    VValue before = arithmetic ? map_entry_value(p, map, key, false, oper.line) : (VValue){0};
    VValue value = oper.kind == V_INC || oper.kind == V_DEC ? constant(p, VT_INT, 1)
        : typed_expression(p, 1, value_type);
    value = arithmetic ? updated_value(p, before, value, arithmetic, oper.line) :
                         coerce(p, value_type, value, oper.line, false);
    set_map_entry(p, map, key, value);
}

static VValue unwrap_assignment_target(VParser *p, VValue base, int at) {
    if (!option_type(base.type)) cf_die(at, "V: ? assignment requires an option");
    VValue payload = checked_option(p, base, at, false, false);
    payload.writable = base.writable;
    return payload;
}

static VValue mutable_global_record(VParser *p, const VGlobal *global) {
    if (record_type(single_pointer_target(global->type))) return global_value(p, global);
    VValue base = global_address(p, global);
    base.type = global->type;
    base.writable = true;
    return base;
}

static bool assign_index_method(VParser *p, VToken name, VLexer path, VToken oper, uint8_t arithmetic) {
    if (path.token.kind != '[' || oper.kind == V_DECLARE) return false;
    int local = find_local(p, name.text);
    if (local < 0 || !record_type(method_receiver_type(p->locals[local].type)) ||
        map_type(method_receiver_type(p->locals[local].type))) return false;
    VValue receiver = local_value(p, local);
    int setter = index_method(p, receiver, true, oper.line);
    if (setter < 0) return false;
    VType key = functions[setter].params[1], type = functions[setter].params[2];
    p->lex = path;
    v_advance(&p->lex);
    VValue index = index_argument(p, key, oper.line);
    expect(p, ']', "']' after index");
    expect(p, oper.kind, "assignment after overloaded index");
    VValue before = {0};
    if (arithmetic) {
        int getter = index_method(p, receiver, false, oper.line);
        if (getter < 0) cf_die(oper.line, "V: updating an index requires a getter");
        before = invoke_index_getter(p, getter, receiver, index, oper.line);
    }
    VValue value = oper.kind == V_INC || oper.kind == V_DEC ? constant(p, VT_INT, 1)
        : typed_expression(p, 1, type);
    if (arithmetic) value = updated_value(p, before, value, arithmetic, oper.line);
    VValue args[] = {operator_argument(p, functions[setter].params[0], receiver, oper.line),
                      index, coerce(p, type, value, oper.line, false)};
    invoke_function(p, setter, args, oper.line);
    return true;
}

static bool assign_map_index(VParser *p, VToken name, VLexer path, VToken oper, uint8_t arithmetic, VValue supplied) {
    if ((path.token.kind != '[' && path.token.kind != '.' && path.token.kind != '?') || oper.kind == V_DECLARE) return false;
    int local = find_local(p, name.text);
    const VGlobal *global = local < 0 ? visible_global(p, name.text) : NULL;
    if (local < 0 && (!global || !record_type(global->type))) return false;
    VLexer index_path = path;
    VType map_type_tag = assignment_target_type(p, name, &index_path);
    if (index_path.token.kind != '[' || !map_type(map_type_tag)) return false;
    if (!global && !p->locals[local].mutable && !map_pointer_target(p->locals[local].type) &&
        !shared_field_path(p->locals[local].type, path, NULL))
        cf_die(name.line, "V: cannot assign to immutable '%.*s'", CF_STR_FMT(name.text));
    VValue map = global ? mutable_global_record(p, global) : local_value(p, local);
    if (path.token.kind == '[') map = narrow_option_member(p, map);
    VLexer rhs = p->lex;
    p->lex = path;
    while (token(p).text.ptr != index_path.token.text.ptr) {
        int at = line(p);
        if (take(p, '?')) {
            map = unwrap_assignment_target(p, map, at);
        } else if (take(p, '.')) {
            const VField *reflected = NULL;
            VToken member = field_selector(p, "a field name", &reflected);
            VField field = mutable_field(p, &map, member, reflected);
            map = load_field(p, map, &field);
        } else {
            expect(p, '[', "'[' before array index");
            VValue index = subscript_expression(p, at);
            expect(p, ']', "']' after array index");
            check_index_bounds(p, map, index, at);
            map = load_element(p, map, index);
        }
    }
    VType target = map_pointer_target(map.type);
    if (target) {
        if (!p->unsafe) cf_die(oper.line, "V: indexing a map pointer requires unsafe");
        map = mutable_map_reference(p, map, target);
    }
    if (supplied.type) {
        const VRecord *record = record_of(map.type);
        VType key_type = array_of(record->fields[0].type).element;
        VType value_type = array_of(record->fields[1].type).element;
        expect(p, '[', "'[' before map key");
        VValue key = coerce(p, key_type, typed_expression(p, 1, key_type), oper.line, false);
        expect(p, ']', "']' after map key");
        if (kind(p) != ',' && kind(p) != '=') cf_die(oper.line, "V: expected a direct map assignment");
        set_map_entry(p, map, key, coerce(p, value_type, supplied, oper.line, false));
        p->lex = rhs;
    } else assign_indexed_map(p, map, rhs, oper, arithmetic);
    return true;
}

static bool map_update_operator(int kind) {
    return kind == '=' || kind == V_INC || kind == V_DEC || kind == V_SHL ||
           (kind >= V_ADD_ASSIGN && kind <= V_USHR_ASSIGN);
}

static void assign_indexed_array_reference(VParser *p, VValue array, VLexer rhs, VToken oper) {
    if (oper.kind == V_SHL) cf_die(oper.line, "V: use a mutable array for indexed append");
    guard_or_panic(p, array.wire, "cannot dereference a nil array reference");
    array.type = array_pointer_target(array.type);
    expect(p, '[', "'[' before array index");
    VValue index = subscript_expression(p, oper.line);
    expect(p, ']', "']' after array index");
    if (token(p).text.ptr != oper.text.ptr)
        cf_die(oper.line, "V: expected a direct element assignment through an array pointer");
    VField field = {.type = array_of(array.type).element};
    p->lex = rhs;
    VValue value = oper.kind == V_INC || oper.kind == V_DEC ? constant(p, VT_INT, 1)
        : typed_expression(p, 1, field.type);
    /* The right-hand side can resize the array. Resolve the element in
     * the current storage after evaluating the base, index and value. */
    check_index_bounds(p, array, index, oper.line);
    VValue address = element_address(p, array, index);
    if (oper.kind == '=') {
        value = coerce(p, field.type, value, oper.line, false);
        if (borrows_array(field.type)) {
            VValue owner = load_field(p, array, &array_field_owner);
            if (has_runtime()) {
                VValue fallback = application_allocations(p, oper.line);
                owner.wire = emit(p, OP_MUX, FLAG_PURE, 0, owner.wire, fallback.wire, owner.wire, 0);
            } else {
                guard_or_panic(p, owner.wire, "array mutation requires an allocation owner");
            }
            owner.shared_owner = true;
            value = transfer_array_value(p, value, owner);
        }
    } else {
        value = updated_value(p, load_field(p, address, &field), value, arith_op(oper.kind), oper.line);
    }
    store_field(p, address, &field, value);
}

static void append_array_reference(VParser *p, VValue array, int at) {
    guard_or_panic(p, array.wire, "nil array reference");
    array.type = array_pointer_target(array.type);
    VValue item = array_append_item(p, array.type, at);
    extend_array_binding(p, array, item, array_binding_owner(p, array), false, at);
}

static void assign_pointer(VParser *p, int at, bool grouped);

static bool parenthesized_index_update(VParser *p, bool lower) {
    if (kind(p) != '(') return false;
    if (peek(p) != '*') {
        VLexer end = p->lex;
        if (v_skip_group(&end, '(') && end.token.kind == '[' && v_skip_group(&end, '[') && end.token.kind == '=') {
            if (!lower) return true;
            v_advance(&p->lex);
            VValue pointer = expression(p, 1);
            expect(p, ')', "')' after pointer expression");
            VType target = scalar_pointer_target(pointer.type);
            expect(p, '[', "'[' after indexed expression");
            VValue address;
            if (array_type(pointer.type)) {
                if (!pointer.writable) cf_die(line(p), "V: indexed assignment requires a mutable array");
                target = array_of(pointer.type).element;
                VValue index = subscript_expression(p, end.token.line);
                expect(p, ']', "']' after slice index");
                check_index_bounds(p, pointer, index, end.token.line);
                address = element_address(p, pointer, index);
            } else {
                if (!target) cf_die(line(p), "V: indexed pointer assignment requires a scalar pointer");
                address = scalar_pointer_index(p, pointer, end.token.line);
            }
            expect(p, '=', "'=' after pointer index");
            VValue item = typed_expression(p, 1, target);
            store_field(p, address, &(VField){.type = target}, coerce(p, target, item, end.token.line, false));
            return true;
        }
        VLexer path = p->lex;
        unsigned groups = 0;
        do {
            groups++;
            v_advance(&path);
        } while (path.token.kind == '(');
        if (path.token.kind != V_NAME) return false;
        int local = find_local(p, path.token.text);
        if (lower && (local < 0 || !map_type(p->locals[local].type))) return false;
        v_advance(&path);
        if (path.token.kind != '[') return false;
        VLexer after = path;
        for (unsigned group = 0; group < groups; group++) {
            if (!assignment_path(&after) || after.token.kind != ')') return false;
            v_advance(&after);
        }
        if (!assignment_path(&after) || !map_update_operator(after.token.kind)) return false;
        if (!lower) return true;
        VToken oper = after.token;
        v_advance(&after);
        VValue map = local_value(p, local);
        p->lex = path;
        assign_indexed_map(p, map, after, oper, arith_op(oper.kind));
        return true;
    }
    VLexer after = p->lex;
    if (!v_skip_group(&after, '(')) return false;
    if (after.token.kind == V_INC || after.token.kind == V_DEC) {
        if (!lower) return true;
        VToken update = after.token;
        v_advance(&p->lex);
        v_advance(&p->lex);
        VToken name = expect(p, V_NAME, "a mutable pointer or iteration variable");
        expect(p, ')', "')' after dereferenced variable");
        v_advance(&p->lex);
        int index = find_local(p, name.text);
        if (index < 0 || !p->locals[index].mutable)
            cf_die(name.line, "V: pointer update requires a mutable local");
        const VLocal *local = &p->locals[index];
        VType type = local->iteration_ref ? local->type : scalar_pointer_target(local->type);
        if (!type || (!integer_width(underlying(type)) && !floating(underlying(type))))
            cf_die(name.line, "V: expected a pointer to a number");
        VValue address = local->iteration_ref ? read_slot(p, VT_POINTER, index) : local_value(p, index);
        guard_or_panic(p, address.wire, "cannot update through a nil pointer");
        VField field = {.type = type};
        VValue old = load_field(p, address, &field);
        VValue next = updated_value(p, old, constant(p, VT_INT, 1), arith_op(update.kind), update.line);
        store_field(p, address, &field, next);
        return true;
    }
    if (after.token.kind == '=' || (after.token.kind >= V_ADD_ASSIGN && after.token.kind <= V_USHR_ASSIGN)) {
        if (!lower) return true;
        int at = line(p);
        v_advance(&p->lex);
        v_advance(&p->lex);
        assign_pointer(p, at, true);
        return true;
    }
    bool append = after.token.kind == V_SHL;
    if (!append && (after.token.kind != '[' || !assignment_path(&after))) return false;
    VToken oper = after.token;
    if (!map_update_operator(oper.kind)) return false;
    if (!lower) return true;
    v_advance(&p->lex);
    v_advance(&p->lex);
    VValue reference = expression(p, 1);
    expect(p, ')', "')' after collection reference");
    v_advance(&after);
    if (append) {
        if (!array_pointer_target(reference.type)) cf_die(oper.line, "V: append requires an array reference");
        p->lex = after;
        append_array_reference(p, reference, oper.line);
        return true;
    }
    VType type = map_pointer_target(reference.type);
    if (type) assign_indexed_map(p, mutable_map_reference(p, reference, type), after, oper, arith_op(oper.kind));
    else if (array_pointer_target(reference.type)) assign_indexed_array_reference(p, reference, after, oper);
    else cf_die(oper.line, "V: indexed assignment through a pointer requires a map or array reference");
    return true;
}

/* A pointer field can refer to mutable storage outside an immutable
 * receiver. Do not allow overwriting the pointer field itself. */
static bool indirect_field_write(VType type, VLexer path) {
    while (path.token.kind == '.' && record_type(type)) {
        v_advance(&path);
        VField field;
        if (!select_field(record_of(type), path.token, &field)) return false;
        v_advance(&path);
        type = field.type;
        if (record_type(single_pointer_target(type))) return path.token.kind == '.';
    }
    return false;
}

static VField mutable_field(VParser *p, VValue *base, VToken member, const VField *reflected) {
    *base = narrowed_record_storage(p, *base, member.line);
    VType target = accessible_pointer_target(p, base->type, member.line);
    if (record_type(target)) {
        guard_or_panic(p, base->wire, "cannot dereference a nil struct reference");
        base->type = target;
    }
    if (!record_type(base->type)) cf_die(member.line, "V: field assignment requires a struct");
    const VRecord *record = record_of(base->type);
    VField field;
    bool sum = sum_type(base->type);
    if (sum) {
        bool uniform = true;
        if (!common_sum_field(record, member, &field, &uniform, 0) || !uniform)
            cf_die(member.line, "V: '%.*s' is not a field with shared storage in '%s'",
                   CF_STR_FMT(member.text), record->name);
    } else {
        const VRecord *owner = select_field(record, member, &field);
        if (!owner) cf_die(member.line, "V: unknown field '%.*s' of '%s'", CF_STR_FMT(member.text), record->name);
        /* A reflected write initializes the exact field being visited. The
         * assignment still requires a mutable receiver and a matching owner. */
        if (check_reflected_field_access(p, owner, &field, reflected, member.line))
            field.mutable = field.reflected_write = true;
        resolve_interface_field(p, base, &field);
    }
    if (field.shared) {
        *base = load_field(p, *base, &(VField){.type = VT_POINTER, .offset = field.offset});
        base->writable = true;
        field = (VField){.type = field.type, .mutable = true, .array_binding = array_type(field.type)};
    }
    if (!field.mutable && !p->unsafe)
        cf_die(member.line, "V: field '%.*s' is immutable", CF_STR_FMT(member.text));
    field.mutable = true;
    if (sum) *base = sum_field_address(p, *base, member);
    return field;
}

static void extend_array_binding(VParser *p, VValue binding, VValue item, VValue owner, bool prepend, int at) {
    VValue writer = load_field(p, binding, &array_field_writer);
    VValue owned = compare(p, CC_EQ, writer, binding);
    extend_array(p, binding, item, owner, owned.wire, prepend, at);
}

static bool maps_element_address(VLexer args) {
    if (args.token.kind != '&') return false;
    v_advance(&args);
    if (!cf_str_eq(args.token.text, CF_STR_LIT("it"))) return false;
    v_advance(&args);
    return args.token.kind == ')';
}

static VValue array_operation(VParser *p, VValue array, VToken member, VArrayOperation mode) {
    int at = member.line;
    VType element = array_of(array.type).element;
    bool filter = mode == V_ARRAY_OP_FILTER, count = mode == V_ARRAY_OP_COUNT;
    bool all = mode == V_ARRAY_OP_ALL;
    bool map = mode == V_ARRAY_OP_MAP;
    bool addresses = map && maps_element_address(p->lex);
    if (addresses && !array.stable_record)
        array = retain_local_array(p, array, at, true);
    VType scalar = count ? VT_INT : VT_BOOL;
    VValue result = {0};
    uint16_t matches = WIRE_NONE;
    if (filter) {
        VType type = array_tag(element, 0, at);
        result = stack_value(p, type, reserve_stack(p, V_ARRAY_HEADER, 8));
        store_array_binding(p, result, empty_array(p, type), p->array_scope);
        result.writable = true;
        p->array_scope_used = true;
    } else if (!map) {
        matches = typed_slot(p, scalar);
        write_slot(p, matches, constant(p, scalar, all));
    }
    VValue length = array_length(p, array);
    uint16_t counter = slot(p);
    write_slot(p, counter, constant(p, VT_INT, 0));
    uint32_t setup = label(p), head = label(p), evaluate = label(p), test = label(p);
    uint32_t accept = label(p), step = label(p), done = label(p);
    uint32_t initialize = map ? label(p) : head;
    jump(p, setup);

    mark(p, head);
    VValue index = read_slot(p, VT_INT, counter);
    branch(p, OP_BRNZ, compare(p, CC_GE, index, length).wire, done);
    VValue item = load_element(p, array, index);

    int saved = p->local;
    CfStr parameter = CF_STR_LIT("it");
    bool lambda = take(p, '|');
    if (lambda) {
        parameter = expect(p, V_NAME, "an array lambda parameter").text;
        expect(p, '|', "'|' after the array lambda parameter");
    }
    /* An argument such as spawn read(&it) can outlive this iteration.
     * The special map(&it) form below already uses the original elements. */
    bool retain = !addresses && record_type(element) && retain_local_record(element, addressed_name(parameter));
    if (record_type(element))
        item = retain ? retain_record_storage(p, item, at) : snapshot_record(p, item);
    uint16_t it = typed_slot(p, element);
    p->locals[it] = (VLocal){.name = parameter, .type = element, .previous = saved, .implicit = !lambda,
                             .addressable_record = retain, .stable_record = retain};
    p->local = it;
    if (underlying(element) == VT_STRING) init_string_local(p, it, item);
    else write_slot(p, it, item);
    jump(p, test);

    /* A callback expression runs before the loop. An expression using it
     * runs after each element has been bound. */
    mark(p, evaluate);
    uint32_t first = g_cf.node_count;
    VValue operation;
    if (addresses) {
        v_advance(&p->lex);
        v_advance(&p->lex);
        VValue current = read_slot(p, VT_INT, counter);
        operation = array_type(element) ? mutable_argument(p, load_element(p, array, current))
                                        : element_address(p, array, current);
        operation.type = typed_pointer_tag(element, 1, at);
    } else operation = expression(p, 1);
    expect(p, ')', "')' after array operation");
    p->local = saved;
    bool callback = !lambda && callback_type(operation.type);
    if (callback) {
        for (uint32_t i = first; i < g_cf.node_count; i++) {
            const Node *node = &g_cf.nodes[i];
            if (node->op != OP_FFLOP_RD || node->imm != it) continue;
            if (!map) cf_die(at, "V: a %.*s callback expression cannot refer to 'it'", CF_STR_FMT(member.text));
            /* Mapping a function field produces an array of callbacks. */
            callback = false;
            break;
        }
    }
    VType output = callback ? callback_of(operation.type)->result : operation.type;
    uint32_t fixed = array_of(array.type).length;
    VType mapped_type = map ? array_tag(output, fixed, at) : VT_VOID;
    uint16_t pass = typed_slot(p, map ? output : VT_BOOL);
    uint16_t mapped = map ? typed_slot(p, mapped_type) : WIRE_NONE;
    uint16_t callable = WIRE_NONE;
    if (callback) {
        const VCallback *signature = callback_of(operation.type);
        if (signature->count != 1 || signature->variadic || has_mutable_parameters(signature->mutable_params) ||
            (!map && output != VT_BOOL) || underlying(signature->params[0]) != underlying(element))
            cf_die(at, "V: %.*s requires a function of one array element%s", CF_STR_FMT(member.text),
                   map ? "" : " returning bool");
        callable = typed_slot(p, operation.type);
        write_slot(p, callable, operation);
        jump(p, initialize);
    } else {
        VType numeric = numeric_base(operation.type);
        if (count && (integer_width(numeric) || floating(numeric)))
            operation = compare(p, CC_NE, operation, constant(p, numeric, 0));
        if (!map) require_type(at, VT_BOOL, operation);
        write_slot(p, pass, operation);
        jump(p, accept);
    }

    mark(p, test);
    if (callback) {
        operation = read_slot(p, operation.type, callable);
        uint16_t valid = compare(p, CC_NE, operation, constant(p, VT_POINTER, 0)).wire;
        guard_or_panic(p, valid, "cannot call a nil function");
        item = local_value(p, it);
        write_slot(p, pass, invoke_v_callback(p, operation, output, &item, 1));
    } else {
        jump(p, evaluate);
    }
    mark(p, accept);
    if (map) {
        VValue value = read_slot(p, output, pass);
        if (borrows_array(output)) {
            value = transfer_array_value(p, value, p->array_scope);
            p->array_scope_used = true;
        }
        VValue address = element_address(p, read_slot(p, mapped_type, mapped), read_slot(p, VT_INT, counter));
        store_field(p, address, &(VField){.type = output}, value);
    } else {
        branch(p, all ? OP_BRNZ : OP_BRZ, read_slot(p, VT_BOOL, pass).wire, step);
        if (filter) {
            extend_array_binding(p, result, local_value(p, it), p->array_scope, false, at);
        } else if (count) {
            VValue previous = read_slot(p, VT_INT, matches);
            write_slot(p, matches, int_op(p, OP_ADD, previous, constant(p, VT_INT, 1)));
        } else {
            write_slot(p, matches, constant(p, VT_BOOL, !all));
        }
    }
    mark(p, step);
    index = read_slot(p, VT_INT, counter);
    write_slot(p, counter, int_op(p, OP_ADD, index, constant(p, VT_INT, 1)));
    jump(p, head);
    mark(p, setup);
    jump(p, callback ? evaluate : initialize);
    if (map) {
        mark(p, initialize);
        result = fixed ? reserve_array_literal(p, mapped_type, fixed)
                       : allocate_array(p, mapped_type, length, length, p->array_scope);
        p->array_scope_used |= !fixed;
        write_slot(p, mapped, result);
        jump(p, head);
    }
    mark(p, done);
    if (map) {
        result = read_slot(p, mapped_type, mapped);
        result.writable = true;
        return result;
    }
    return filter ? result : read_slot(p, scalar, matches);
}

static VValue prepend_array(VParser *p, VValue array, int at) {
    array = array_method_binding(p, array, "prepend", at);
    VValue item = array_method_item(p, array_of(array.type).element, at);
    expect(p, ')', "')' after prepend argument");
    extend_array_binding(p, array, item, array_binding_owner(p, array), true, at);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static VValue array_append_item(VParser *p, VType type, int at) {
    if (!array_type(type) || array_of(type).length) cf_die(at, "V: append requires a dynamic array");
    return array_growth_argument(p, array_of(type).element, at);
}

static void append_array_element(VParser *p, VValue array, int at) {
    if (!array.element_owner) cf_die(at, "V: cannot append to borrowed array storage");
    VValue item = array_append_item(p, array.type, at);
    VValue owner = {.type = VT_POINTER, .wire = array.element_owner - 1, .shared_owner = true};
    extend_array_binding(p, mutable_argument(p, array), item, owner, false, at);
}

static void append_map_array(VParser *p, VValue map, int at) {
    if (!map.writable) cf_die(at, "V: indexed append requires a mutable map");
    const VRecord *record = record_of(map.type);
    VType key_type = array_of(record->fields[0].type).element;
    VValue key = coerce(p, key_type, typed_expression(p, 1, key_type), at, false);
    expect(p, ']', "']' after map key");
    VLexer rhs = p->lex;
    if (!assignment_path(&rhs) || rhs.token.kind != V_SHL)
        cf_die(at, "V: expected '<<' after map array entry");
    VToken oper = rhs.token;
    v_advance(&rhs);
    update_map_path(p, map, key, rhs, oper, 0);
}

static void append_optional_array(VParser *p, VValue option, int at, bool local) {
    VValue source = checked_option(p, option, at, false, false);
    expect(p, V_SHL, "'<<' after optional array");
    VValue item = array_append_item(p, source.type, at);
    VValue owner = local ? p->array_scope : application_allocations(p, at);
    if (local) p->array_scope_used = true;
    VValue binding = new_array_binding(p, source, owner);
    extend_array_binding(p, binding, item, owner, false, at);
    store_field(p, option, &record_of(option.type)->fields[0], binding);
}

static void append_array_path(VParser *p, VValue base, int at) {
    /* The RHS can rebind a pointer along a selector chain. Resolve those
     * fields after evaluating the item, leaving indexed paths in source order. */
    VLexer path = p->lex, end = {0};
    VValue prepared = {0};
    if (kind(p) == '.') {
        VLexer rhs = path;
        while (rhs.token.kind == '.') {
            v_advance(&rhs);
            if (!word_token(rhs.token)) break;
            v_advance(&rhs);
        }
        if (rhs.token.kind == V_SHL) {
            VLexer check = path;
            VType type = path_value_type(p, base.type, &check, true);
            VType target = array_pointer_target(type);
            if (target) type = target;
            if (array_type(type) && check.token.kind == V_SHL) {
                p->lex = rhs;
                v_advance(&p->lex);
                prepared = array_append_item(p, type, at);
                end = p->lex;
                p->lex = path;
            }
        }
    }
    for (;;) {
        if (take(p, '[')) {
            if (map_type(base.type)) {
                append_map_array(p, base, at);
                return;
            }
            if (!array_type(base.type) || !base.writable)
                cf_die(at, "V: indexed append requires a mutable array");
            VValue index = subscript_expression(p, at);
            expect(p, ']', "']' after array index");
            check_index_bounds(p, base, index, at);
            base = temporary_sum_receiver(p, load_element(p, base, index));
            if (!take(p, V_SHL)) continue;
            append_array_element(p, base, at);
            return;
        }
        if (!take(p, '.')) cf_die(at, "V: cannot append to borrowed array storage");
        VField field = mutable_field(p, &base, expect_member_name(p, "an array field name"), NULL);
        if (option_type(field.type) && take(p, '?')) {
            append_optional_array(p, load_field(p, base, &field), at, false);
            return;
        }
        if (take(p, V_SHL)) {
            VType target = array_pointer_target(field.type);
            VType type = target ? target : field.type;
            if (!array_type(type)) cf_die(at, "V: append requires an array field");
            if (array_of(type).length) cf_die(at, "V: cannot append to a fixed array");
            if (!target && !field.array_binding) cf_die(at, "V: cannot append to borrowed array storage");
            VValue binding = target ? load_field(p, base, &field) : record_at(p, base, type, field.offset);
            if (target) {
                guard_or_panic(p, binding.wire, "nil array reference");
                binding.type = type;
            }
            VValue item = prepared.type ? prepared : array_growth_argument(p, array_of(binding.type).element, at);
            if (prepared.type) p->lex = end;
            extend_array_binding(p, binding, item, array_binding_owner(p, binding), false, at);
            return;
        }
        base = load_field(p, base, &field);
    }
}

static void append_array_statement(VParser *p) {
    VToken name = expect(p, V_NAME, "an array name");
    int index = find_local(p, name.text);
    VLocal *local = index < 0 ? NULL : &p->locals[index];
    VType map = local ? map_pointer_target(local->type) : VT_VOID;
    if (local && !map && !local->mutable && !shared_field_path(local->type, p->lex, NULL))
        cf_die(name.line, "V: cannot append to immutable '%.*s'", CF_STR_FMT(name.text));
    if (local && option_type(local->type) && kind(p) == V_SHL) {
        VValue option = local_value(p, index);
        VValue payload = narrow_option_member(p, option);
        if (!array_type(payload.type) || array_of(payload.type).length)
            cf_die(name.line, "V: append requires a dynamic array");
        v_advance(&p->lex);
        VValue array = addressable_array_field(p, option, &record_of(option.type)->fields[0], name.line);
        VValue item = array_append_item(p, array.type, name.line);
        extend_array_binding(p, array, item, array_binding_owner(p, array), false, name.line);
        return;
    }
    if (local && option_type(local->type) && take(p, '?')) {
        bool scoped = !local->borrowed_record && !local->stable_record && !local->element_ref && !local->shared;
        append_optional_array(p, local_value(p, index), name.line, scoped);
        return;
    }
    const VGlobal *global = local ? NULL : visible_global(p, name.text);
    if (kind(p) == '.' || kind(p) == '[') {
        VValue base = global ? mutable_global_record(p, global) : local_value(p, index);
        if (map) {
            if (!p->unsafe) cf_die(name.line, "V: indexing a map pointer requires unsafe");
            base = mutable_map_reference(p, base, map);
        }
        append_array_path(p, base, name.line);
        return;
    }
    expect(p, V_SHL, "'<<' after array name");
    VType type = local ? local->type : global->type;
    VType target = array_pointer_target(type);
    if (target) {
        VValue array = local ? local_value(p, index) : global_value(p, global);
        append_array_reference(p, array, name.line);
        return;
    }
    if (array_of(type).length) cf_die(name.line, "V: cannot append to a fixed array");
    if (local && local->element_ref) {
        append_array_element(p, local_value(p, index), name.line);
        return;
    }
    VType element = array_of(type).element;
    VValue item = array_growth_argument(p, element, name.line);
    if (local) {
        VValue array = read_slot(p, type, index);
        VValue owner = local->borrowed_array ? array_binding_owner(p, array) : p->array_scope;
        extend_array_binding(p, array, item, owner, false, name.line);
    } else {
        if (!has_runtime())
            cf_die(name.line, "V: appending to a global array requires an application or test entry point");
        VValue array = global_address(p, global);
        array.type = type;
        extend_array(p, array, item, application_allocations(p, name.line), WIRE_NONE, false, name.line);
    }
}

static void assign_pointer(VParser *p, int at, bool grouped) {
    if (!p->unsafe) cf_die(at, "V: assignment through a pointer requires unsafe");
    VValue address;
    int index = grouped && kind(p) == V_NAME && peek(p) == ')' ? find_local(p, token(p).text) : -1;
    if (index >= 0 && p->locals[index].element_ref && !pointer_type(p->locals[index].type)) {
        VType pointer = typed_pointer_tag(p->locals[index].type, 1, at);
        address = read_slot(p, pointer, index);
        v_advance(&p->lex);
    } else address = grouped ? expression(p, 1) : prefix(p);
    if (grouped) expect(p, ')', "')' after dereferenced pointer");
    VType type = pointer_type(address.type)
        ? pointer_types.data[underlying(address.type) - VT_POINTER_BASE].pointee : VT_VOID;
    if (!type) cf_die(at, "V: assignment through a pointer requires a typed reference");
    bool option = option_type(type);
    uint8_t arithmetic = 0;
    if (kind(p) >= V_ADD_ASSIGN && kind(p) <= V_USHR_ASSIGN) {
        arithmetic = arith_op(kind(p));
        v_advance(&p->lex);
    } else expect(p, '=', "'=' after dereferenced value");
    VType expected = option ? record_of(type)->fields[0].type : type;
    VValue value = typed_expression(p, 1, expected);
    guard_or_panic(p, address.wire, "cannot assign through a nil reference");
    if (arithmetic)
        value = updated_value(p, load_field(p, address, &(VField){.type = type}), value, arithmetic, at);
    if (option && value.type == VT_NONE) {
        store_field(p, address, &sum_tag_field, constant(p, VT_INT, 0));
    } else {
        value = coerce(p, type, value, at, false);
        if (borrows_array(type)) {
            if (!option || !has_runtime())
                cf_die(at, "V: cannot replace borrowed array storage");
            /* The option can outlive this function even when it was empty. */
            value = transfer_array_value(p, value, application_allocations(p, at));
        }
        store_field(p, address, &(VField){.type = type}, value);
    }
}

static VValue borrow_local_array_element(VParser *p) {
    VLexer after = p->lex;
    if (after.token.kind != '&') return (VValue){0};
    int at = after.token.line;
    v_advance(&after);
    if (after.token.kind != V_NAME) return (VValue){0};
    int local = find_local(p, after.token.text);
    if (local < 0 || p->locals[local].mutable || p->locals[local].array_parameter ||
        !array_type(p->locals[local].type))
        return (VValue){0};
    VType element = array_of(p->locals[local].type).element;
    if (!vlib_scalar_receiver(underlying(element))) return (VValue){0};
    v_advance(&after);
    if (after.token.kind != '[' || !v_skip_group(&after, '[')) return (VValue){0};
    int next = after.token.kind;
    if (next && next != '}' && next != ';' &&
        (after.token.line == at || precedence(next) || next == '[' || next == '.' ||
         next == '!' || next == '?' || next == V_OR_BLOCK))
        return (VValue){0};

    /* Only the declaration consumes this address. Later reads use the original
     * array backing, whose allocation belongs to the enclosing function. */
    v_advance(&p->lex);
    v_advance(&p->lex);
    expect(p, '[', "'[' after array name");
    return array_element_reference(p, local_value(p, local), at);
}

static bool assign_string_length(VParser *p, int index, VLexer path, VToken oper, uint8_t arithmetic, VValue value) {
    if (underlying(p->locals[index].type) != VT_STRING || path.token.kind != '.') return false;
    v_advance(&path);
    if (!cf_str_eq(path.token.text, CF_STR_LIT("len"))) return false;
    v_advance(&path);
    if (path.token.text.ptr != oper.text.ptr) return false;
    if (!p->unsafe) cf_die(oper.line, "V: assigning a string length requires unsafe");
    VValue text = local_value(p, index);
    VValue length = collection_length(p, text, oper.line);
    VValue size = arithmetic ? updated_value(p, length, value, arithmetic, oper.line)
                             : coerce(p, VT_INT, value, oper.line, false);
    VValue zero = constant(p, VT_INT, 0);
    uint16_t nonnegative = compare(p, CC_GE, size, zero).wire;
    uint16_t fits = compare(p, CC_LE, size, length).wire;
    guard_or_panic(p, op(p, OP_AND, nonnegative, fits), "V string length exceeds its original bounds");
    VValue shortened = slice_string(p, text, zero, size, length, false, oper.line);
    store_field(p, read_slot(p, VT_POINTER, index), &(VField){.type = text.type}, shortened);
    if (p->locals[index].string_size) write_string_size(p, p->locals[index].string_size, shortened);
    return true;
}

static void store_result(VParser *p, VValue destination, VValue value, bool global, int at);

static void assignment_body(VParser *p, VAssignment context, VValue supplied, VValue *previous) {
    int at = line(p);
    if (cf_str_eq(token(p).text, CF_STR_LIT("C")) && peek(p) == '.') {
        v_advance(&p->lex);
        v_advance(&p->lex);
        VToken name = expect(p, V_NAME, "a C variable name");
        const VGlobal *cglobal = find_global(current_module(p), name.text);
        if (cglobal && cglobal->c_extern) {
            expect(p, '=', "'=' in C variable assignment");
            VValue value = coerce(p, cglobal->type,
                                  supplied.type ? supplied : typed_expression(p, 1, cglobal->type), at, false);
            store_field(p, global_address(p, cglobal), &(VField){.type = cglobal->type}, value);
            return;
        }
        const VForeign *variable = find_foreign(name.text);
        if (!variable) variable = register_libc_variable(p, name);
        if (!variable || !variable->address) cf_die(at, "V: C variable '%.*s' is not writable", CF_STR_FMT(name.text));
        expect(p, '=', "'=' in C variable assignment");
        VType type = variable->result;
        VValue value = coerce(p, type, supplied.type ? supplied : typed_expression(p, 1, type), at, false);
        store_field(p, foreign_variable_address(p, variable), &(VField){.type = type}, value);
        return;
    }
    if (array_append_start(p)) {
        append_array_statement(p);
        return;
    }
    if (take(p, '*')) {
        assign_pointer(p, at, false);
        return;
    }
    VToken names[V_MAX_TUPLE_ITEMS];
    VLexer paths[V_MAX_TUPLE_ITEMS] = {0};
    bool shared[V_MAX_TUPLE_ITEMS], mutable[V_MAX_TUPLE_ITEMS], vol[V_MAX_TUPLE_ITEMS];
    VValue roots[V_MAX_TUPLE_ITEMS] = {0};
    unsigned count = 0;
    do {
        if (count == V_MAX_TUPLE_ITEMS) cf_die(line(p), "V: too many assignment targets");
        shared[count] = shared_modifier(p);
        if (shared[count]) v_advance(&p->lex);
        mutable[count] = shared[count] || take(p, V_MUT) || (count && mutable[0] && !shared[0]);
        vol[count] = mutable[count] && !shared[count] && kind(p) == V_NAME && peek(p) == V_NAME &&
            cf_str_eq(token(p).text, CF_STR_LIT("volatile"));
        if (vol[count]) v_advance(&p->lex);
        VLexer selector = p->lex;
        if (reference_field_root(&selector)) {
            names[count] = token(p);
            if (take(p, '(')) {
                expect(p, '*', "'*' in dereferenced target");
                roots[count] = expression(p, 1);
                expect(p, ')', "')' after pointer");
            } else {
                const char *outer = p->assignment_selector;
                p->assignment_selector = selector.token.text.ptr;
                roots[count] = expression(p, 1);
                p->assignment_selector = outer;
            }
            if (!record_type(single_pointer_target(roots[count].type)))
                cf_die(at, "V: dereferencing a field requires a struct reference");
        } else names[count] = expect(p, V_NAME, "a variable name");
        paths[count] = p->lex;
        if (!assignment_path(&p->lex)) cf_die(names[count].line, "V: invalid assignment target");
        count++;
    } while (take(p, ','));
    VToken oper = token(p);
    if (oper.kind == V_DECLARE && context == V_FOR_POST)
        cf_die(oper.line, "V: declarations are illegal in a for post clause");
    uint8_t arithmetic = arith_op(oper.kind);
    if (oper.kind != '=' && oper.kind != V_DECLARE &&
        !(count == 1 && (oper.kind == V_INC || oper.kind == V_DEC ||
                        (oper.kind >= V_ADD_ASSIGN && oper.kind <= V_USHR_ASSIGN))))
        cf_die(oper.line, "V: expected an assignment or update");
    v_advance(&p->lex);
    if (!roots[0].type && !supplied.type && count == 1 && !mutable[0] && assign_index_method(p, names[0], paths[0], oper, arithmetic)) return;
    if (!roots[0].type && !supplied.type && count == 1 && !mutable[0] && assign_map_index(p, names[0], paths[0], oper, arithmetic, supplied)) return;
    VType expected[V_MAX_TUPLE_ITEMS] = {0};
    if (oper.kind == '=' || arithmetic) {
        for (unsigned i = 0; i < count; i++) {
            VLexer path = paths[i];
            expected[i] = roots[i].type ? path_value_type(p, roots[i].type, &path, false)
                                        : assignment_target_type(p, names[i], &path);
        }
    }
    VValue values[V_MAX_TUPLE_ITEMS];
    VValue first = {0};
    if (oper.kind == V_DECLARE && context == V_ASSIGN_STATEMENT && count == 1 && !mutable[0] && !p->unsafe)
        first = borrow_local_array_element(p);
    bool element_borrow = first.type != VT_VOID;
    if (supplied.type) first = supplied;
    else if (!element_borrow)
        first = oper.kind == V_INC || oper.kind == V_DEC ? constant(p, VT_INT, 1) :
                typed_expression(p, 1, expected[0]);
    if (oper.kind == V_DECLARE) first = narrow_option_declaration(p, first);
    const VRecord *tuple = tuple_type(first.type) && kind(p) != ',' ? record_of(first.type) : NULL;
    if (tuple && count != tuple->field_count) cf_die(oper.line, "V: assignment needs %u targets", tuple->field_count);
    for (unsigned i = 0; i < count; i++) {
        if (tuple) values[i] = load_field(p, first, &tuple->fields[i]);
        else if (!i) values[i] = first;
        else {
            expect(p, ',', "',' between assignment values");
            values[i] = typed_expression(p, 1, expected[i]);
            if (oper.kind == V_DECLARE) values[i] = narrow_option_declaration(p, values[i]);
        }
        if (count > 1 && record_type(values[i].type)) values[i] = snapshot_record(p, values[i]);
        if (count > 1 && oper.kind == '=') values[i] = snapshot_fixed_array(p, values[i]);
    }
    for (unsigned i = 0; i < count; i++) {
        VToken name = names[i];
        VValue value = values[i];
        bool has_path = paths[i].token.kind == '#' || paths[i].token.kind == '.' || paths[i].token.kind == '[' || paths[i].token.kind == '?';
        if (oper.kind == V_DECLARE) {
            if (has_path) cf_die(name.line, "V: a declaration cannot target a field or array element");
            VType callback = single_pointer_target(value.type);
            if (value.pointer_identity && callback_type(callback) && !translated_file(p))
                value = callback_reference(p, load_field(p, value, &(VField){.type = callback}), name.line);
            if (vol[i]) {
                if (!uses_mutable_cell(value.type)) cf_die(name.line, "V: volatile requires a scalar local");
                uint16_t slot = add_local(p, name, value.type, true);
                p->locals[slot].volatile_cell = true;
                init_scalar_local(p, slot, value, addressed_name(name.text) != NULL);
            } else if (shared[i]) store_shared(p, name, value);
            else store_local(p, name, mutable[i] || context == V_FOR_INIT, value);
            if (element_borrow && !cf_str_eq(name.text, CF_STR_LIT("_")))
                p->locals[p->local].element_borrow = true;
            continue;
        }
        if (mutable[i]) cf_die(name.line, "V: expected ':=' after mutable variable name");
        if (oper.kind == '=' && !has_path && cf_str_eq(name.text, CF_STR_LIT("_"))) continue;
        if (!roots[i].type && (count > 1 || supplied.type) && has_path &&
            assign_map_index(p, name, paths[i], oper, arithmetic, value)) continue;
        int index = roots[i].type ? -1 : find_local(p, name.text);
        const VLocal *local = index < 0 ? NULL : &p->locals[index];
        if (local && !has_path && oper.kind == '=' && value.closure_function && callback_type(value.type)) {
            const VFunction *fn = &functions[value.closure_function - 1];
            for (uint16_t j = 0; j < fn->capture_count; j++) {
                const VField *capture = &closure_captures.data[fn->capture_start + j];
                if (!cf_str_eq(capture->name, name.text) || capture->captured_cell) continue;
                /* The self capture denotes the newly assigned closure. */
                VValue context = constant(p, VT_I64, INT64_MAX);
                context.wire = op(p, OP_AND, value.wire, context.wire);
                context.type = VT_POINTER;
                store_field(p, context, capture, coerce(p, capture->type, value, at, false));
            }
        }
        if (local && local->projection && !has_path && oper.kind == '=' && value.type != local->type) {
            int source = narrowing.data[local->projection - 1].mutable_local - 1;
            VType sum = p->locals[source].type;
            if (value.type == sum || sum_variant_index(record_of(sum), value.type, value.numeric_spelling) >= 0) {
                index = source;
                local = &p->locals[index];
            }
        }
        const VGlobal *global = local || roots[i].type ? NULL : visible_global(p, name.text);
        if (!roots[i].type && !local && !global) cf_die(name.line, "V: unknown variable '%.*s'", CF_STR_FMT(name.text));
        bool pointer_write = local &&
            ((paths[i].token.kind == '[' && scalar_pointer_target(local->type)) ||
             (p->unsafe && paths[i].token.kind == '.' &&
              record_type(single_pointer_target(local->type))) ||
             (p->unsafe && indirect_field_write(local->type, paths[i])));
        if (local && !local->mutable && !pointer_write && !translated_file(p) &&
            !shared_field_path(local->type, paths[i], NULL))
            cf_die(name.line, "V: cannot assign to immutable '%.*s'", CF_STR_FMT(name.text));
        if (local && assign_string_length(p, index, paths[i], oper, arithmetic, value)) continue;
        VField storage = {0};
        const VField *field = NULL;
        VValue base = {0};
        bool array_length_target = false;
        bool retained_target = !local || local->addressable_record || local->element_ref || local->borrowed_array;
        if (global && global->c_initializer.kind) cf_die(name.line, "V: use a C-initialized global by address");
        if (global && !has_path) {
            if (result_type(global->type)) {
                if (oper.kind != '=') cf_die(oper.line, "V: a result assignment requires '='");
                store_result(p, global_value(p, global), value, true, oper.line);
                continue;
            }
            if (array_type(global->type)) {
                storage.inline_array = array_of(global->type).length != 0;
                storage.array_binding = !storage.inline_array;
            }
            storage.type = global->type;
            field = &storage;
            base = global_address(p, global);
        } else if (has_path) {
            if (roots[i].type) {
                base = roots[i];
            } else if (global && array_type(global->type) && (paths[i].token.kind == '[' || paths[i].token.kind == '#')) {
                base = global_value(p, global);
                base.writable = true;
            } else if (global) {
                if (!record_type(global->type) && !record_type(single_pointer_target(global->type)))
                    cf_die(name.line, "V: global field assignment requires a struct");
                base = mutable_global_record(p, global);
            } else {
                base = local_value(p, index);
            }
            VLexer after = p->lex;
            p->lex = paths[i];
            while (kind(p) == '.' || kind(p) == '[' || kind(p) == '?' || kind(p) == '#') {
                if (field) base = load_field(p, base, field);
                if (take(p, '?')) {
                    base = unwrap_assignment_target(p, base, name.line);
                    field = NULL;
                    continue;
                }
                field = &storage;
                bool gated = take(p, '#');
                bool slice = kind(p) == '[' && slice_path(p->lex);
                if (take(p, '[')) {
                    base = narrow_option_member(p, base);
                    VType scalar = gated ? VT_VOID : scalar_pointer_target(base.type);
                    if (scalar) {
                        storage = (VField){.type = scalar, .mutable = true};
                        base = scalar_pointer_index(p, base, name.line);
                        continue;
                    }
                    VType array_target = array_pointer_target(base.type);
                    if (array_target) {
                        if (!p->unsafe) cf_die(name.line, "V: indexing an array pointer requires unsafe");
                        guard_or_panic(p, base.wire, "cannot dereference a nil array reference");
                        base.type = array_target;
                    }
                    if (!array_type(base.type) || !base.writable)
                        cf_die(name.line, "V: indexed assignment requires a mutable array");
                    if (slice) {
                        base = indexed_value(p, base, gated, name.line);
                        if (kind(p) != '[') cf_die(name.line, "V: expected an element after an assigned slice");
                        field = NULL;
                        continue;
                    }
                    VValue subscript = subscript_expression(p, name.line);
                    expect(p, ']', "']' after array index");
                    if (gated) subscript = relative_index(p, collection_bound(p, subscript, name.line), array_length(p, base));
                    check_index_bounds(p, base, subscript, name.line);
                    VType element = array_of(base.type).element;
                    base = element_address(p, base, subscript);
                    storage = (VField){.type = element, .mutable = true};
                    continue;
                }
                expect(p, '.', "'.' before assigned field");
                const VField *reflected = NULL;
                VToken member = field_selector(p, "an assigned field name", &reflected);
                base = narrow_option_member(p, base);
                retained_target |= record_type(single_pointer_target(base.type));
                if (underlying(base.type) == VT_STRING && cf_str_eq(member.text, CF_STR_LIT("str")) && kind(p) == '[') {
                    base.type = typed_pointer_tag(VT_BYTE, 1, member.line);
                    field = NULL;
                } else if (array_type(base.type) && cf_str_eq(member.text, CF_STR_LIT("len"))) {
                    if (!p->unsafe && current_module(p) != V_BUILTIN_NAMESPACE)
                        cf_die(member.line, "V: assigning an array length requires unsafe");
                    if (array_of(base.type).length) cf_die(member.line, "V: cannot change a fixed array length");
                    if (!writable_array(base))
                        cf_die(member.line, "V: assigning an array length requires a mutable array header");
                    base = mutable_argument(p, base);
                    storage = (VField){.type = VT_INT, .offset = V_ARRAY_LENGTH};
                    array_length_target = true;
                } else if (array_type(base.type) && cf_str_eq(member.text, CF_STR_LIT("flags"))) {
                    base = array_method_binding(p, base, "assigning array flags", member.line);
                    storage = (VField){.type = array_flags_type, .offset = V_ARRAY_FLAGS};
                } else {
                    storage = mutable_field(p, &base, member, reflected);
                }
            }
            p->lex = after;
        } else if (local->scalar_offset || local->element_ref || underlying(local->type) == VT_STRING) {
            storage.type = local->type;
            storage.volatile_cell = local->volatile_cell;
            field = &storage;
            base = local->scalar_offset ? scalar_local_address(p, local) : read_slot(p, VT_POINTER, index);
            base.element_owner = local->element_owner;
        }
        VType target = field ? field->type : local->type;
        if (oper.kind == '=' && option_type(target) && value.type == record_of(target)->fields[0].type) {
            VValue dest = field ? record_at(p, base, target, field->offset) : local_value(p, index);
            uint32_t fact = save_narrowing((VNarrowing){.address = option_address(dest), .member_only = true}, at);
            p->narrowing = join_narrowing(p->narrowing, fact, at);
        }
        if (oper.kind == '=' && record_type(target) && p->narrowing) {
            VValue dest = field ? record_at(p, base, target, field->offset) : local_value(p, index);
            p->narrowing = after_record_store(p->narrowing, dest.wire, value.type, at);
        }
        if (arithmetic && field && sum_type(target) && p->narrowing) {
            VValue sum = load_field(p, base, field);
            const VNarrowing *fact = find_narrowing(p->narrowing, sum.wire, true);
            if (fact && fact->mutable_test) {
                int variant = sum_type_index(target, fact->target, fact->spelling, at);
                VValue tag = load_field(p, sum, &sum_tag_field);
                guard_or_panic(p, compare(p, CC_EQ, tag, constant(p, VT_INT, variant)).wire,
                               "sum value changed after a type check");
                base = sum;
                storage = record_of(target)->fields[variant];
                field = &storage;
                target = field->type;
            }
        }
        /* A mutable struct parameter is an implicit pointer. Assigning an
         * explicit pointer redirects the parameter. Assigning a value still
         * writes through it to the current object. */
        if (!field && oper.kind == '=' && local->mutable_parameter && comptime_struct_type(target) &&
            underlying(single_pointer_target(value.type)) == underlying(target)) {
            value.type = target;
            write_slot(p, index, value);
            continue;
        }
        if (local && local->iteration_ref && !has_path && array_type(target) && array_of(target).length)
            field = NULL; /* Write into the existing row, preserving outstanding references. */
        if (field && (field->array_binding || (base.element_owner && array_type(target))) && oper.kind == '=') {
            VValue binding = field->array_binding ? record_at(p, base, field->type, field->offset)
                                                  : mutable_argument(p, load_field(p, base, field));
            if (field->array_binding && has_runtime()) {
                /* A record created by vcalloc_heap has no field initializers.
                 * Its first array assignment can outlive the assigning frame. */
                uint32_t ready = label(p);
                branch(p, OP_BRNZ, load_field(p, binding, &array_field_owner).wire, ready);
                init_array_owner(p, binding, application_allocations(p, oper.line));
                mark(p, ready);
            }
            replace_array_binding(p, binding, coerce(p, target, value, oper.line, false));
            continue;
        }
        if (!field && oper.kind == '=' &&
            (local->array_binding || (local->borrowed_array && !array_of(target).length))) {
            VValue binding = read_slot(p, target, index);
            value = coerce(p, target, value, oper.line, false);
            if (local->borrowed_array) replace_array_binding(p, binding, value);
            else store_array_binding(p, binding, value, p->array_scope);
            continue;
        }
        /* Fixed arrays own their elements. Rebinding the descriptor would alias
         * a source field or a loop temporary and detach existing views. */
        if (!field && oper.kind == '=' && array_type(target) && array_of(target).length) {
            storage = (VField){.type = target, .inline_array = true};
            field = &storage;
            base = (VValue){.type = VT_POINTER, .wire = array_data(p, local_value(p, index))};
        }
        VType stored = field && field->inline_array ? array_of(target).element : target;
        bool map = map_type(target);
        bool local_array = array_type(target) && !field && !local->borrowed_array;
        if (arithmetic) {
            if (map) cf_die(oper.line, "V: a map assignment requires '='");
            VValue before = field && (!local || has_path) ? load_field(p, base, field) : local_value(p, index);
            *previous = before;
            value = updated_value(p, before, value, arithmetic, oper.line);
        } else {
            if (field && field->reflected_write && enum_type(target) && integer_width(value.type)) {
                /* Reflected initialization accepts the enum's underlying
                 * integer. Keep the usual range checks for that type. */
                value = coerce(p, underlying(target), value, oper.line, false);
                value.type = target;
            } else {
                /* Assignment converts a wide integer to the destination
                 * width. Calls still require an explicit conversion. */
                bool wide_assignment = (target == VT_U32 || target == VT_INT) &&
                                       (value.type == VT_I64 || value.type == VT_USIZE);
                value = coerce(p, target, value, oper.line, wide_assignment);
            }
            if (map) {
                VValue current = field ? load_field(p, base, field) : local_value(p, index);
                value = transfer_array_value(p, value, map_allocation_owner(p, current));
            } else if (!local_array && borrows_array(stored)) {
                if (retained_target && !has_runtime())
                    cf_die(oper.line, "V: replacing borrowed array storage requires an application entry point");
                VValue owner = retained_target ? application_allocations(p, oper.line) : p->array_scope;
                if (!retained_target) p->array_scope_used = true;
                value = transfer_array_value(p, value, owner);
            }
        }
        if (array_length_target) {
            uint16_t nonnegative = compare(p, CC_GE, value, constant(p, VT_INT, 0)).wire;
            uint16_t fits = compare(p, CC_LE, value, array_capacity(p, base)).wire;
            guard_or_panic(p, op(p, OP_AND, nonnegative, fits), "array length out of capacity");
        }
        if (field) {
            store_field(p, base, field, value);
            if (local && !has_path && underlying(target) == VT_STRING && local->string_size)
                write_string_size(p, local->string_size, value);
        }
        else if (record_type(value.type)) {
            VValue destination = option_type(local->type) && local->mutable_parameter
                ? read_slot(p, local->type, index) : local_value(p, index);
            copy_record(p, destination, value);
        }
        else {
            if (local->buffer_slot) write_buffer_storage(p, local->buffer_slot, value);
            write_slot(p, index, value);
        }
    }
}

static VValue assignment_with_value(VParser *p, VAssignment context, VValue supplied) {
    int id = kind(p) == V_NAME ? find_local(p, token(p).text) : -1;
    unsigned base = p->defer_count;
    VLexer path = p->lex;
    VField field;
    if (id >= 0) v_advance(&path);
    bool selector = id >= 0 && shared_field_path(p->locals[id].type, path, &field);
    uint32_t offset = selector ? field.offset + 1 : 0;
    if (id >= 0 && (p->locals[id].shared || selector) && !shared_modifier(p)) {
        bool held = false;
        for (unsigned i = 0; i < base; i++)
            held |= p->defers[i].locked_local == id + 1 && p->defers[i].locked_field == offset;
        if (!held) {
            if (base == V_MAX_DEPTH) cf_die(line(p), "V: too many locks");
            VValue lock;
            if (selector) {
                lock = load_field(p, local_value(p, id), &(VField){.type = VT_POINTER, .offset = field.offset});
                lock.wire = op(p, OP_SUB, lock.wire, constant(p, VT_USIZE, V_LOCK_BYTES).wire);
            } else lock = shared_lock_address(p, id);
            shared_lock_call(p, "pthread_rwlock_wrlock", lock, false);
            p->defers[p->defer_count++] = (VDefer){.unlock = lock.wire + 1, .locked_local = id + 1, .locked_field = offset};
        }
    }
    VValue previous = {0};
    assignment_body(p, context, supplied, &previous);
    emit_defers(p, base);
    p->defer_count = base;
    return previous;
}

static void assignment(VParser *p, VAssignment context) {
    assignment_with_value(p, context, (VValue){0});
}

static void replay_defer(VParser *p, VDefer defer) {
    if (defer.unlock) {
        uint32_t done = label(p);
        if (defer.skip_unlock) branch(p, OP_BRNZ, defer.skip_unlock - 1, done);
        shared_lock_call(p, "pthread_rwlock_unlock", (VValue){.type = VT_POINTER, .wire = defer.unlock - 1}, false);
        mark(p, done);
        return;
    }
    VLexer after = p->lex;
    VLoop *loop = p->loop;
    int locals = p->local;
    bool unsafe = p->unsafe, in_defer = p->in_defer;
    p->lex = defer.body;
    p->local = defer.locals;
    p->unsafe = defer.unsafe;
    p->in_defer = true;
    p->loop = NULL;
    block(p, NULL);
    p->lex = after;
    p->local = locals;
    p->unsafe = unsafe;
    p->in_defer = in_defer;
    p->loop = loop;
}

static void emit_defers(VParser *p, unsigned first) {
    for (unsigned i = p->defer_count; i > first; i--) replay_defer(p, p->defers[i - 1]);
}

static void record_defer(VParser *p) {
    if (p->in_defer) cf_die(line(p), "V: defer blocks cannot be nested");
    bool function_scope = take(p, '(');
    if (function_scope) {
        expect(p, V_FN, "'fn' in defer(fn)");
        expect(p, ')', "')' in defer(fn)");
    }
    if (kind(p) != '{') cf_die(line(p), "V: expected a defer block");
    VDefer defer = {.body = p->lex, .locals = p->local, .unsafe = p->unsafe};
    skip_block(&p->lex);
    if (!function_scope) {
        if (p->block_depth == 1 && !p->in_defer) {
            if (p->root_defer_count == V_MAX_DEPTH) cf_die(line(p), "V: too many function-body defer blocks");
            p->root_defers[p->root_defer_count++] = defer;
            return;
        }
        if (p->defer_count == V_MAX_DEPTH) cf_die(line(p), "V: too many pending defer blocks");
        p->defers[p->defer_count++] = defer;
        return;
    }
    if (p->function_defer_count == V_MAX_DEPTH) cf_die(line(p), "V: too many defer(fn) blocks");
    unsigned id = p->function_defer_count++;
    p->function_defers[id] = defer;
    uint16_t counter = p->function_defer_base + (uint16_t)id;
    VValue count = read_slot(p, VT_INT, counter);
    write_slot(p, counter, int_op(p, OP_ADD, count, constant(p, VT_INT, 1)));
}

static void emit_return(VParser *p, VValue value) {
    uint16_t saved = p->return_slot;
    if (value.type != VT_VOID && (p->defer_count || p->root_defer_count || saved != WIRE_NONE)) {
        if (saved == WIRE_NONE) p->return_slot = saved = typed_slot(p, value.type);
        write_slot(p, saved, value);
    }
    if (p->function_defer_base != WIRE_NONE) {
        if (p->return_count == V_MAX_DEPTH) cf_die(line(p), "V: too many return paths with defer(fn)");
        uint32_t resume = label(p);
        unsigned id = p->return_count++;
        p->return_targets[id] = resume;
        write_slot(p, p->resume_slot, constant(p, VT_INT, id));
        jump(p, p->return_label);
        mark(p, resume);
    }
    emit_defers(p, 0);
    for (unsigned i = p->root_defer_count; i; i--) replay_defer(p, p->root_defers[i - 1]);
    if (saved != WIRE_NONE) value = read_slot(p, value.type, saved);
    if (cf_target_dos32() && g_cf.main_core_id >= 0 && p->core == &g_cf.cores[g_cf.main_core_id]) {
        /* Keep the entry return visible to the direct DOS console writer. */
        emit(p, OP_RET, flags(value.type), 0, value.wire, WIRE_NONE, WIRE_NONE, 0);
        return;
    }
    if (p->exit_label == UINT32_MAX) p->exit_label = label(p);
    if (value.type != VT_VOID) {
        if (p->exit_slot == WIRE_NONE) p->exit_slot = typed_slot(p, value.type);
        write_slot(p, p->exit_slot, value);
    }
    p->exit_type = value.type;
    jump(p, p->exit_label);
}

static void retain_returned_array_reference(VParser *p, const VFunction *function) {
    VType target = returned_array_target(function->result);
    if (!target || !has_runtime()) return;
    bool result = result_type(function->result);
    VType type = result ? result_payload_type(function->result) : function->result;
    uint32_t done = label(p);
    VValue destination = {0}, array;
    if (result) {
        destination = read_slot(p, function->result, 0);
        branch(p, OP_BRNZ, load_field(p, destination, &result_error_field).wire, done);
        array = load_result_payload(p, destination);
    } else {
        array = read_slot(p, type, p->exit_slot);
    }
    branch(p, OP_BRZ, array.wire, done);
    /* Forward references from the caller unchanged, even for an unbound value. */
    for (uint8_t i = 0; i < function->param_count; i++) {
        if (underlying(array_pointer_target(function->params[i])) != underlying(target)) continue;
        VValue input = read_slot(p, type, i + result);
        branch(p, OP_BRNZ, compare(p, CC_EQ, array, input).wire, done);
    }
    /* A guard can create a persistent header over a temporary argument's
     * data. Keep that header shared, but move the data before its frame exits. */
    VValue owner = load_field(p, array, &array_field_owner);
    uint32_t retain = label(p);
    branch(p, OP_BRZ, owner.wire, retain);
    branch(p, OP_BRNZ, compare(p, CC_EQ, owner, p->array_scope).wire, retain);
    VValue backing = load_field(p, array, &array_data_owner);
    branch(p, OP_BRNZ, compare(p, CC_NE, backing, p->array_scope).wire, done);
    array.type = target;
    replace_array_binding(p, array, array);
    jump(p, done);
    mark(p, retain);
    VValue retained = transfer_array(p, array, application_allocations(p, line(p)), V_RECORD_TRANSFER, true);
    retained.type = type;
    if (result) store_result_payload(p, destination, retained);
    else write_slot(p, p->exit_slot, retained);
    mark(p, done);
}

static VValue transfer_returned_array(VParser *p, VValue value) {
    if (!borrows_array(value.type)) return value;
    return copy_array_value(p, value, read_slot(p, VT_POINTER, p->array_owner_slot), V_RECORD_SHARE);
}

static VValue result_expression_value(VParser *p, VType type, VValue value, int at) {
    VType payload_type = result_payload_type(type);
    /* A value that fits the success type takes precedence over implicit
     * IError boxing, including a narrowed reference to a concrete error. */
    if (record_type(payload_type) && underlying(single_pointer_target(value.type)) == underlying(payload_type))
        return coerce(p, payload_type, value, at, false);
    if ((underlying(payload_type) == VT_POINTER && c_pointer(value.type)) ||
        (interface_type(payload_type) && record_type(interface_tag(value.type)) &&
         comptime_implements(p, value.type, payload_type)))
        return value;
    if (value.type != type && underlying(value.type) != VT_ERROR &&
        underlying(value.type) != underlying(payload_type)) {
        VValue error = pack_record_error(p, value, at);
        if (error.type) value = error;
    }
    return value;
}

static bool result_failure(VType result, VValue value) {
    /* In !IError an ordinary error value is a payload. Only a direct
     * constructor, a rethrown err or propagation signals failure. */
    return underlying(value.type) == VT_ERROR &&
           (value.failure || underlying(result_payload_type(result)) != VT_ERROR);
}

static void store_result(VParser *p, VValue destination, VValue value, bool global, int at) {
    VType type = destination.type;
    VType payload_type = result_payload_type(type);
    if (global && value.type == VT_NONE) {
        store_field(p, destination, &result_error_field, none_error(p));
        return;
    }
    value = result_expression_value(p, type, value, at);
    if (result_failure(type, value)) {
        store_field(p, destination, &result_error_field, value);
        return;
    }
    uint32_t done = UINT32_MAX;
    if (result_type(value.type)) {
        if ((payload_type == VT_VOID) != (result_payload_type(value.type) == VT_VOID))
            cf_die(at, "V: incompatible void result conversion");
        VValue error = load_field(p, value, &result_error_field);
        store_field(p, destination, &result_error_field, error);
        if (payload_type == VT_VOID) return;
        done = label(p);
        branch(p, OP_BRNZ, error.wire, done);
        value = load_result_payload(p, value);
    } else {
        store_field(p, destination, &result_error_field, constant(p, VT_ERROR, 0));
    }
    VValue payload = coerce(p, payload_type, value, at, false);
    if (global && borrows_array(payload.type))
        payload = transfer_array_value(p, payload, application_allocations(p, at));
    else if (!global)
        payload = transfer_returned_array(p, payload);
    store_result_payload(p, destination, payload);
    if (done != UINT32_MAX) mark(p, done);
}

static void return_result(VParser *p, VValue value, int at) {
    if (p->in_defer) cf_die(at, "V: return is illegal inside defer");
    if (p->noreturn) cf_die(at, "V: @[noreturn] functions cannot return");
    store_result(p, read_slot(p, p->result_type, 0), value, false, at);
    emit_return(p, (VValue){.type = VT_VOID, .wire = WIRE_NONE});
}

static VValue convert_tuple(VParser *p, VType type, VValue value, int at) {
    const VRecord *tuple = record_of(type);
    const VRecord *source = record_of(value.type);
    VValue converted = new_record(p, type);
    for (uint32_t i = 0; i < tuple->field_count; i++) {
        const VField *dst = &tuple->fields[i];
        VValue item = load_field(p, value, &source->fields[i]);
        store_field(p, converted, dst, coerce(p, dst->type, item, at, false));
    }
    return converted;
}

static VValue tuple_expression(VParser *p, VType type, int at) {
    VType payload = option_type(type) ? record_of(type)->fields[0].type : type;
    if (!tuple_type(payload)) return typed_expression(p, 1, type);
    const VRecord *tuple = record_of(payload);
    int start = kind(p);
    bool control = start == V_IF || start == V_MATCH || start == V_CT_IF || start == V_CT_MATCH || start == V_UNSAFE;
    VValue first = typed_expression(p, 1, control ? payload : tuple->fields[0].type);
    if (kind(p) != ',') {
        if (!tuple_type(first.type) || first.type == payload) return first;
        return coerce(p, payload, first, at, false);
    }
    bool all_none = option_type(type) && first.type == VT_NONE;
    VValue value = new_record(p, payload);
    store_field(p, value, &tuple->fields[0], coerce(p, tuple->fields[0].type, first, at, false));
    for (uint8_t i = 1; i < tuple->field_count; i++) {
        expect(p, ',', "',' between tuple values");
        const VField *field = &tuple->fields[i];
        VValue item = typed_expression(p, 1, field->type);
        all_none &= item.type == VT_NONE;
        store_field(p, value, field, coerce(p, field->type, item, at, false));
    }
    if (kind(p) == ',') cf_die(line(p), "V: too many tuple values");
    return all_none ? (VValue){.type = VT_NONE} : value;
}

static VValue branch_expression(VParser *p, const VJoin *join, int at) {
    if (join->arm_enum && kind(p) == '.') return typed_expression(p, 1, join->arm_enum);
    if (join->fallback_payload) return tuple_expression(p, join->fallback_payload, at);
    VType expected = tuple_type(join->type) ? join->type : join->expected;
    if (record_type(expected) && record_of(expected)->anonymous_source &&
        (kind(p) == V_STRUCT || kind(p) == V_UNION)) return typed_expression(p, 1, expected);
    if (kind(p) == '[' && peek(p) == ']' && (array_type(join->type) || array_type(expected)))
        return typed_expression(p, 1, array_type(join->type) ? join->type : expected);
    if (tuple_type(expected)) return tuple_expression(p, expected, at);
    if (variant_destination(expected) || (p->bindings && expected)) return typed_expression(p, 1, expected);
    if (enum_type(join->type)) return typed_expression(p, 1, join->type);
    VValue items[V_MAX_TUPLE_ITEMS];
    VType types[V_MAX_TUPLE_ITEMS];
    uint8_t count = 0;
    items[0] = expression(p, 1);
    if (items[0].terminates || kind(p) != ',') return items[0];
    do {
        VValue item = count ? expression(p, 1) : items[0];
        if (!item.type || item.terminates) cf_die(at, "V: tuple elements require a value");
        types[count] = item.type;
        items[count++] = record_type(item.type) ? snapshot_record(p, item) : item;
        if (count == V_MAX_TUPLE_ITEMS && kind(p) == ',') cf_die(at, "V: too many tuple values");
    } while (take(p, ','));
    VValue value = new_record(p, tuple_tag(p, types, count, at));
    const VRecord *tuple = record_of(value.type);
    for (uint8_t i = 0; i < count; i++) store_field(p, value, &tuple->fields[i], items[i]);
    return value;
}

static void return_statement(VParser *p, int at) {
    if (p->in_defer) cf_die(at, "V: return is illegal inside defer");
    if (p->in_constant) cf_die(at, "V: return is illegal in a constant initializer");
    if (p->noreturn) cf_die(at, "V: @[noreturn] functions cannot return");
    bool entry = g_cf.main_core_id >= 0 && p->core == &g_cf.cores[g_cf.main_core_id];
    VValue value = {.type = VT_VOID, .wire = WIRE_NONE};
    if (entry) {
        value = constant(p, VT_INT, 0);
    } else if (result_type(p->result_type)) {
        VType payload = result_payload_type(p->result_type);
        unsigned previous = p->result_return_depth;
        p->result_return_depth = p->depth + 1;
        if (payload != VT_VOID || (kind(p) != '}' && kind(p) != ';' && line(p) == at))
            value = tuple_expression(p, payload, at);
        p->result_return_depth = previous;
        if (value.terminates) return;
        return_result(p, value, at);
        return;
    } else if (p->result_type != VT_VOID) {
        if (void_option(p->result_type) && (kind(p) == '}' || kind(p) == ';' || line(p) != at)) {
            return_option_status(p, true, at);
            return;
        }
        value = coerce(p, p->result_type, tuple_expression(p, p->result_type, at), at, false);
        if (callback_type(value.type) && value.local_method)
            cf_die(at, "V: a method value with a mutable local receiver cannot escape its call site");
        if (callback_type(value.type) && !p->core->is_static) value = foreign_callback_value(p, value);
        const VFunction *function = &functions[p->core - g_cf.cores];
        if (underlying(value.type) == VT_STRING &&
            (function->sized_params || vlib_string_receiver(function->receiver, current_module(p)))) {
            VValue size_out = read_slot(p, VT_POINTER, p->core->num_params - 1);
            store_field(p, size_out, &(VField){.type = VT_INT, .packed_int = true}, collection_length(p, value, at));
        }
        value = transfer_returned_array(p, value);
        if (record_type(value.type)) {
            copy_record(p, read_slot(p, value.type, 0), value);
            value = (VValue){.type = VT_VOID, .wire = WIRE_NONE};
        }
    }
    emit_return(p, value);
}

/* Find the end of a control expression when deciding whether it is the tail
 * value of an enclosing block. Inside parenthesized tests, braces belong to
 * the nested expression and cannot start this construct's body. */
static bool control_is_tail(VLexer lex, bool fallback_only) {
    int control = lex.token.kind;
    int alternative = control == V_CT_IF ? V_CT_ELSE : control == V_IF ? V_ELSE : 0;
    do {
        v_advance(&lex);
        unsigned parens = 0;
        while (lex.token.kind && (lex.token.kind != '{' || parens)) {
            if (lex.token.kind == '(') parens++;
            if (lex.token.kind == ')' && parens) parens--;
            v_advance(&lex);
        }
        if (!lex.token.kind) return false;
        skip_block(&lex);
        if (!alternative || lex.token.kind != alternative) break;
        v_advance(&lex);
        if (lex.token.kind != '{') continue;
        skip_block(&lex);
        break;
    } while (lex.token.kind == control);
    if (lex.token.kind == V_OR_BLOCK) return true;
    if (fallback_only) return false;
    if (lex.token.kind == '.' || (!lex.newline_before && (lex.token.kind == '[' || precedence(lex.token.kind))))
        return true;
    if (lex.token.kind == ';') v_advance(&lex);
    return lex.token.kind == '}';
}

static bool is_exit_call(const VParser *p) {
    CfStr name = token(p).text;
    return kind(p) == V_NAME && (cf_str_eq(name, CF_STR_LIT("panic")) || cf_str_eq(name, CF_STR_LIT("exit"))) &&
           peek(p) == '(';
}

static bool static_local_start(const VParser *p) {
    VLexer after = p->lex;
    if (after.token.kind == V_MUT) v_advance(&after);
    if (!cf_str_eq(after.token.text, CF_STR_LIT("static"))) return false;
    v_advance(&after);
    if (after.token.kind != V_NAME) return false;
    v_advance(&after);
    return after.token.kind == V_DECLARE;
}

static bool select_start(VParser *p) {
    return kind(p) == V_NAME && peek(p) == '{' && cf_str_eq(token(p).text, CF_STR_LIT("select"));
}

static bool takes_value(VParser *p) {
    switch (kind(p)) {
    case V_STRUCT: return peek(p) != V_NAME;
    case V_IF: case V_MATCH: case V_CT_IF: case V_CT_MATCH: case V_UNSAFE: return control_is_tail(p->lex, false);
    case V_FOR: case V_CT_FOR: case V_BREAK: case V_CONTINUE: case V_RETURN: case V_DEFER:
    case V_GOTO: case V_ASSERT: case V_MUT: case '{': case ';': return false;
    case '*': return !assignment_start(p);
    case V_NAME: return peek(p) != ':' && !assignment_start(p) && !is_exit_call(p) &&
                        !static_local_start(p) && !select_start(p);
    default: return true;
    }
}

static bool lower_untyped_enum_branch(VParser *p, VJoin *join) {
    if (join->type || join->expected || p->expected_enum || kind(p) != '.') return false;
    VLexer after = p->lex;
    v_advance(&after);
    VToken member = after.token;
    if (!word_token(member)) return false;
    v_advance(&after);
    if (after.token.kind == ';') v_advance(&after);
    if (after.token.kind != '}') return false;
    p->lex = after;

    /* Each enum uses an integer slot. A typed arm supplies the member's value. */
    if (join->slot == WIRE_NONE) join->slot = slot(p);
    VValue value = {.type = VT_I64, .wire = emit(p, OP_CONST, FLAG_PURE, 0,
                        WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(0))};
    write_slot(p, join->slot, value);
    VPendingEnum *data = V_RESERVE(pending_enums, pending_enums.count + 1, member.line, "V: cannot record an inferred enum member");
    data[pending_enums.count++] = (VPendingEnum){member, join->pending_enum, value.wire};
    join->pending_enum = (uint32_t)pending_enums.count;
    return true;
}

static bool block(VParser *p, VJoin *join) {
    enter(p);
    p->block_depth++;
    uint64_t retained[PNR_WORDS];
    memcpy(retained, p->retained_slots, sizeof(retained));
    expect(p, '{', "'{'");
    VType outer_record = p->local_record;
    int locals = p->local;
    uint32_t narrowing = p->narrowing;
    unsigned defer_base = p->defer_count;
    bool terminates = false, yielded = false, missing = false;
    while (kind(p) && kind(p) != '}') {
        if (kind(p) == V_NAME && peek(p) == ':') {
            terminates = false;
            p->narrowing = narrowing;
        }
        if (join && lower_untyped_enum_branch(p, join)) {
            yielded = true;
        } else if (join && takes_value(p)) {
            int at = line(p);
            bool call_statement = false;
            if (kind(p) == V_NAME) {
                VLexer path = p->lex;
                v_advance(&path);
                call_statement = assignment_path(&path) && path.token.kind == '(';
            }
            unsigned previous = p->result_return_depth;
            if (join->returns_result) p->result_return_depth = p->depth + 1;
            VValue value = branch_expression(p, join, at);
            p->result_return_depth = previous;
            take(p, ';');
            if (value.terminates) {
                terminates = true;
                continue;
            }
            if (kind(p) != '}' && value.type != VT_VOID && !call_statement)
                cf_die(at, "V: branch value must be the final expression");
            if (kind(p) == '}' && value.type != VT_VOID) {
                if (join->returns_result && result_type(p->result_type)) {
                    value = result_expression_value(p, p->result_type, value, at);
                    if (result_type(value.type) || result_failure(p->result_type, value)) {
                        return_result(p, value, at);
                        terminates = true;
                        continue;
                    }
                }
                /* An option context permits none but ordinary defaults still match the payload. */
                if (join->fallback_payload && value.type != VT_NONE && value.type != join->expected)
                    value = coerce(p, join->fallback_payload, value, at, false);
                if (join->discard) (void)coerce(p, join->type, value, at, false);
                else if (value.type == VT_NONE && !join->expected && !option_type(join->type))
                    missing = true;
                else store_join_value(p, join, value, at);
                yielded = true;
            }
        } else {
            uint16_t first_slot = p->reuse_slot < p->reuse_end ? p->reuse_slot : p->core->num_locals;
            terminates |= statement(p);
            take(p, ';');
            /* Only expression temporaries expire here. Retain active bindings
             * and keep the enclosing loop and branch slots below first_slot. */
            if (p->function_defer_base == WIRE_NONE && !p->comptime_field && !p->in_defer &&
                !p->in_constant && p->core->num_locals >= MAX_LOCALS / 2) {
                retain_local_slots(p);
                p->reuse_slot = first_slot;
                p->reuse_end = p->core->num_locals;
            }
        }
    }
    expect(p, '}', "'}'");
    if (!terminates) {
        if (join && !join->discard && !yielded) cf_die(line(p), "V: branch needs a value");
        emit_defers(p, defer_base);
        if (missing) {
            if (!join->none_label) join->none_label = label(p) + 1;
            jump(p, join->none_label - 1);
        }
    }
    p->defer_count = defer_base;
    p->local_record = outer_record;
    p->local = locals;
    p->narrowing = terminates ? narrowing : surviving_narrowing(narrowing, p->narrowing, line(p));
    memcpy(p->retained_slots, retained, sizeof(retained));
    p->block_depth--;
    p->depth--;
    return terminates;
}

static VValue condition(VParser *p) {
    int at = line(p);
    VValue value = expression(p, 1);
    if (pointer_type(value.type)) return compare(p, CC_NE, value, constant(p, value.type, 0));
    require_type(at, VT_BOOL, value);
    return value;
}

static unsigned read_guard_bindings(VParser *p, VToken names[V_MAX_TUPLE_ITEMS], bool mutable[V_MAX_TUPLE_ITEMS]) {
    VLexer next = p->lex;
    unsigned count = 0;
    do {
        bool mut = next.token.kind == V_MUT;
        if (mut) v_advance(&next);
        if (next.token.kind != V_NAME) return 0;
        if (count == V_MAX_TUPLE_ITEMS) cf_die(next.token.line, "V: too many if guard bindings");
        mutable[count] = mut;
        names[count++] = next.token;
        v_advance(&next);
        if (next.token.kind != ',') break;
        v_advance(&next);
    } while (true);
    if (next.token.kind != V_DECLARE) return 0;
    v_advance(&next);
    p->lex = next;
    return count;
}

static void bind_mutable_variant(VParser *p, VToken name, VValue value, const VField *field, int at) {
    VType type = field->type;
    uint16_t slot = typed_slot(p, VT_POINTER);
    p->locals[slot] = (VLocal){.name = name.text, .previous = p->local, .type = type, .mutable = true,
        .element_ref = uses_mutable_cell(type), .borrowed_record = record_type(type),
        .addressable_record = record_type(type), .borrowed_array = array_type(type)};
    p->local = slot;
    VValue address = value.payload_address ? (VValue){.type = VT_POINTER, .wire = value.payload_address - 1} :
                     array_type(type) ? addressable_array_field(p, value, field, at)
                                      : record_at(p, value, VT_POINTER, field->offset);
    write_slot(p, slot, address);
}

/* Only project a mutable slot when the entire condition implies its
 * type test. In particular, a successful disjunction is insufficient. */
static void bind_guarded_variants(VParser *p, uint32_t id, int at) {
    if (!id) return;
    VNarrowing fact = narrowing.data[id - 1];
    if (fact.left) {
        bind_guarded_variants(p, fact.left, at);
        bind_guarded_variants(p, fact.right, at);
    } else if (fact.mutable_local) {
        int index = fact.mutable_local - 1;
        VValue value = local_value(p, index);
        int variant = sum_type_index(value.type, fact.target, fact.spelling, at);
        VToken name = {.text = p->locals[index].name, .kind = V_NAME, .line = at};
        bind_mutable_variant(p, name, value, &record_of(value.type)->fields[variant], at);
        p->locals[p->local].projection = id;
    }
}

static VValue branch_if_false(VParser *p, uint32_t otherwise, VValue *test) {
    VToken names[V_MAX_TUPLE_ITEMS];
    bool mutable[V_MAX_TUPLE_ITEMS];
    unsigned count = read_guard_bindings(p, names, mutable);
    if (!count) {
        bool outer = p->in_if_condition;
        p->in_if_condition = true;
        *test = condition(p);
        p->in_if_condition = outer;
        branch(p, OP_BRZ, test->wire, otherwise);
        return (VValue){0};
    }

    unsigned outer_guard = p->guard_depth;
    p->guard_depth = p->depth + 1;
    VValue value = expression(p, 1);
    p->guard_depth = outer_guard;
    VValue payload, error = {0};
    if (option_type(value.type)) {
        VValue tag = load_field(p, value, &sum_tag_field);
        branch(p, OP_BRZ, tag.wire, otherwise);
        if (count == 1 && mutable[0] && value.borrowed_option && !void_option(value.type) &&
            !cf_str_eq(names[0].text, CF_STR_LIT("_"))) {
            const VField *field = &record_of(value.type)->fields[0];
            bind_mutable_variant(p, names[0], value, field, names[0].line);
            return error;
        }
        payload = load_option_payload(p, value);
        /* Ownership mode cannot move a field out of a global record. The
         * successful guard owns its payload independently of later reads. */
        if (value.global_record && borrows_array(payload.type) && v_has_define(CF_STR_LIT("ownership"), false)) {
            p->array_scope_used = true;
            payload = copy_array_value(p, payload, p->array_scope, V_RECORD_CLONE);
        }
    } else {
        if (!result_type(value.type)) cf_die(names[0].line, "V: an if guard requires an option or result");
        error = load_field(p, value, &result_error_field);
        branch(p, OP_BRNZ, error.wire, otherwise);
        payload = load_result_payload(p, value);
    }
    if (count == 1) {
        if (payload.type != VT_VOID || !cf_str_eq(names[0].text, CF_STR_LIT("_")))
            store_local(p, names[0], mutable[0], payload);
    } else {
        if (!tuple_type(payload.type) || record_of(payload.type)->field_count != count)
            cf_die(names[0].line, "V: if guard payload must have %u values", count);
        const VRecord *tuple = record_of(payload.type);
        for (unsigned i = 0; i < count; i++)
            store_local(p, names[i], mutable[i], load_field(p, payload, &tuple->fields[i]));
    }
    return error;
}

static bool incompatible_method_arm(const VParser *p);
static int reflected_name_guard(const VParser *p);

static bool runtime_if_arm(VParser *p, VJoin *join, bool unreachable) {
    if (unreachable || (!join && p->comptime_field && incompatible_method_arm(p))) {
        skip_block(&p->lex);
        return false;
    }
    return block(p, join);
}

static bool inference_find_block(VLexer *lex);

/* When the final else returns the original guarded value, earlier arms
 * must store their narrower results in the same sum or interface. */
static VType guarded_else_type(const VParser *p, VValue test) {
    if (!test.narrow_if_true || test.narrow_if_false) return VT_VOID;
    VLexer arm = p->lex;
    while (v_skip_group(&arm, '{') && arm.token.kind == V_ELSE) {
        v_advance(&arm);
        if (arm.token.kind == V_IF) {
            if (!inference_find_block(&arm)) break;
            continue;
        }
        if (arm.token.kind != '{') break;
        v_advance(&arm);
        if (arm.token.kind != V_NAME) break;
        int local = find_local(p, arm.token.text);
        if (local < 0 || !narrowed_local_type(test.narrow_if_true, local) ||
            narrowed_local_type(p->narrowing, local)) break;
        v_advance(&arm);
        if (arm.token.kind == ';') v_advance(&arm);
        VType type = p->locals[local].type;
        if (arm.token.kind == '}' && (sum_type(type) || interface_type(type))) return type;
        break;
    }
    return VT_VOID;
}

static bool if_control(VParser *p, VJoin *join) {
    uint32_t end = label(p);
    bool terminates = true;
    bool selected = false;
    int locals = p->local;
    uint32_t outer = p->narrowing;
    VValue error;
    do {
        uint32_t otherwise = label(p);
        VValue test = {0};
        uint32_t previous = p->narrowing;
        int guard = !join && p->comptime_field ? reflected_name_guard(p) : -1;
        error = branch_if_false(p, otherwise, &test);
        if (join && !join->type && !join->expected) join->expected = guarded_else_type(p, test);
        bind_guarded_variants(p, test.narrow_if_true, line(p));
        p->narrowing = join_narrowing(previous, test.narrow_if_true, line(p));
        bool arm_terminates = runtime_if_arm(p, join, selected || guard == 0);
        if (!arm_terminates) outer = surviving_narrowing(outer, p->narrowing, line(p));
        selected |= guard == 1;
        p->narrowing = join_narrowing(previous, test.narrow_if_false, line(p));
        p->local = locals;
        terminates &= arm_terminates;
        if (!arm_terminates) jump(p, end);
        mark(p, otherwise);
        if (!take(p, V_ELSE)) {
            if (join) cf_die(line(p), "V: an if expression requires else");
            mark(p, end);
            if (!terminates) p->narrowing = outer;
            return false;
        }
    } while (take(p, V_IF));
    if (error.type) bind_error(p, error);
    terminates &= runtime_if_arm(p, join, selected);
    p->local = locals;
    p->narrowing = surviving_narrowing(outer, p->narrowing, line(p));
    mark(p, end);
    return terminates;
}

static bool match_variants(VParser *p, VJoin *join, VValue subject, VToken local, bool mutable) {
    const VRecord *sum = sum_type(subject.type) ? record_of(subject.type) : NULL;
    bool error = underlying(subject.type) == VT_ERROR;
    VValue tag = error ? error_tag(p, subject)
                       : sum ? load_field(p, subject, &sum_tag_field) : interface_match_tag(p, subject);
    uint32_t end = label(p);
    uint64_t covered = 0;
    bool terminates = true;
    expect(p, '{', "'{' in match");
    while (kind(p) && kind(p) != '}' && kind(p) != V_ELSE) {
        uint32_t next = label(p), bodies[V_MAX_SUM_VARIANTS];
        int variants[V_MAX_SUM_VARIANTS];
        bool specialize = sum && local.kind;
        int source = specialize ? find_local(p, local.text) : -1;
        bodies[0] = label(p);
        unsigned count = 0;
        int variant = 0;
        VType type;
        do {
            int at = line(p);
            CfStr spelling = variant_spelling(p, token(p));
            type = parse_type(p);
            if (sum) {
                variant = sum_type_index(subject.type, type, spelling, at);
                uint64_t bit = UINT64_C(1) << variant;
                if (covered & bit) cf_die(at, "V: duplicate match case for '%s'", type_name(type));
                covered |= bit;
            } else {
                variant = interface_tag(type);
                if (!error) variant = interface_identity(variant, at);
                else if (variant == VT_MESSAGE_ERROR) variant = VT_ERROR;
            }
            VValue matches = !sum && interface_type(type) ? dynamic_interface_check(p, subject, type, NULL, at)
                                                          : compare(p, CC_EQ, tag, constant(p, VT_INT, variant));
            if (specialize) {
                variants[count] = variant;
                if (count) bodies[count] = label(p);
            }
            branch(p, OP_BRNZ, matches.wire, bodies[specialize ? count : 0]);
            count++;
        } while (take(p, ',') && kind(p) != '{');
        jump(p, next);
        /* Each sum variant can place a shared field at a different offset. */
        VLexer arm = p->lex;
        for (unsigned i = 0; i < (specialize ? count : 1); i++) {
            p->lex = arm;
            mark(p, bodies[i]);
            if (specialize) variant = variants[i];
            int locals = p->local;
            uint32_t previous = p->narrowing;
            if (specialize && mutable) {
                bind_mutable_variant(p, local, subject, &sum->fields[variant], local.line);
            } else if (specialize) {
                VValue value = load_field(p, subject, &sum->fields[variant]);
                uint16_t slot = typed_slot(p, value.type);
                p->locals[slot] = (VLocal){.name = local.text, .previous = locals, .type = value.type};
                p->local = slot;
                if (underlying(value.type) == VT_STRING) init_string_local(p, slot, value);
                else write_slot(p, slot, value);
            } else if (count == 1) {
                CfStr spelling = sum ? sum->fields[variant].name : (CfStr){0};
                uint32_t fact = save_narrowing((VNarrowing){.address = subject.wire, .target = type,
                    .spelling = spelling, .mutable_test = mutable}, line(p));
                p->narrowing = join_narrowing(fact, previous, line(p));
            }
            if (specialize && count > 1) p->locals[p->local].aggregate_slot = source + 1;
            bool arm_terminates = block(p, join);
            p->local = locals;
            p->narrowing = previous;
            terminates &= arm_terminates;
            if (!arm_terminates) jump(p, end);
        }
        mark(p, next);
    }
    if (take(p, V_ELSE)) {
        terminates &= block(p, join);
    } else {
        if (!sum) cf_die(line(p), "V: interface match requires else");
        if (covered != (UINT64_C(1) << sum->field_count) - 1)
            cf_die(line(p), "V: match must cover every variant of '%s' or use else", sum->name);
        guard_or_panic(p, constant(p, VT_BOOL, 0).wire, "invalid sum type tag");
    }
    expect(p, '}', "'}' after match cases");
    mark(p, end);
    return terminates;
}

static VValue compare_match_pattern(VParser *p, uint8_t cc, VValue subject, VValue pattern, int at) {
    if (cc == CC_EQ) {
        if (pattern.type == VT_NONE && underlying(subject.type) == VT_ERROR)
            return compare(p, CC_EQ, error_tag(p, subject), constant(p, VT_INT, 0));
        if (record_type(single_pointer_target(subject.type)) && record_type(pattern.type)) {
            guard_or_panic(p, subject.wire, "cannot match a nil struct reference");
            subject.type = single_pointer_target(subject.type);
        }
        if (array_type(subject.type) || record_type(subject.type))
            return field_equality(p, subject, pattern, at);
    }
    subject.type = numeric_base(subject.type);
    pattern.type = numeric_base(pattern.type);
    if (!integer_width(subject.type) || !integer_width(pattern.type)) {
        require_type(at, subject.type, pattern);
        return compare(p, cc, subject, pattern);
    }

    return compare_integers(p, cc, subject, pattern);
}

static bool match_starts_with_type(const VParser *p) {
    VLexer arm = p->lex;
    v_advance(&arm);
    while (arm.token.kind == '[' || arm.token.kind == '&' || arm.token.kind == V_AND ||
           arm.token.kind == '?' || arm.token.kind == V_CHAN) {
        if (arm.token.kind == '[') {
            if (!v_skip_group(&arm, '[')) return false;
        } else {
            v_advance(&arm);
        }
    }
    VToken name = arm.token;
    if (name.kind != V_NAME) return false;
    v_advance(&arm);
    int module = current_module(p);
    if (arm.token.kind == '.') {
        module = v_find_import(&p->program->files[p->file], name.text, false);
        if (module < 0) return false;
        v_advance(&arm);
        name = arm.token;
        if (name.kind != V_NAME || !declared_type((uint16_t)module, name.text)) return false;
        v_advance(&arm);
    } else if (builtin_type(name) || bound_type(p, name.text)) {
        return arm.token.kind == '{' || arm.token.kind == ',';
    } else {
        module = type_member_module(p, name.text);
        if (module < 0) return false;
    }
    return arm.token.kind == '{' || arm.token.kind == ',' ||
           (find_generic_record((uint16_t)module, name.text) >= 0 &&
            (type_application_followed_by(arm, '{') || type_application_followed_by(arm, ',')));
}

static bool match_control(VParser *p, VJoin *join) {
    if (join) join->infer_branch_integer = true;
    int at = line(p);
    VToken local = {0};
    bool mutable = take(p, V_MUT);
    bool reflected_types = false;
    if (p->comptime_field && kind(p) == V_NAME && peek(p) == '.') {
        VLexer path = p->lex;
        v_advance(&path);
        v_advance(&path);
        reflected_types = cf_str_eq(path.token.text, CF_STR_LIT("typ")) ||
                          cf_str_eq(path.token.text, CF_STR_LIT("unaliased_typ"));
    }
    if (kind(p) == V_NAME && peek(p) == '{' && find_local(p, token(p).text) >= 0)
        local = token(p);
    unsigned previous = p->match_subject_depth;
    p->match_subject_depth = p->depth + 1;
    VValue subject = expression(p, 1);
    p->match_subject_depth = previous;
    /* A trailing or block supplies a missing subject before any pattern
     * is tested. The match arms still use the enclosing expression type. */
    VLexer after = p->lex;
    bool fallback = (option_type(subject.type) || result_type(subject.type)) &&
                    kind(p) == '{' && v_skip_group(&after, '{') && after.token.kind == V_OR_BLOCK;
    if (fallback) {
        VLexer cases = p->lex;
        p->lex = after;
        v_advance(&p->lex);
        enter(p);
        subject = option_type(subject.type) ? checked_option(p, subject, at, true, false)
                                            : checked_result(p, subject, at, true, false);
        p->depth--;
        after = p->lex;
        p->lex = cases;
    }
    if (option_type(subject.type) && match_starts_with_type(p)) subject = narrow_option_member(p, subject);
    if (find_narrowing(p->narrowing, subject.wire, true) && !match_starts_with_type(p))
        subject = narrow_variant_value(p, subject, at);
    if (mutable && local.kind && !p->locals[find_local(p, local.text)].mutable && !pointer_type(subject.type))
        cf_die(at, "V: expected a mutable variant");
    VType target = single_pointer_target(subject.type);
    if ((interface_type(target) || sum_type(target)) && match_starts_with_type(p))
        subject = variant_receiver(p, subject);
    if (sum_type(subject.type) || interface_type(subject.type) ||
        (underlying(subject.type) == VT_ERROR && match_starts_with_type(p))) {
        bool terminates = match_variants(p, join, subject, local, mutable);
        if (fallback) p->lex = after;
        return terminates;
    }
    if (subject.type == VT_VOID || result_type(subject.type))
        cf_die(at, "V: match requires a value");
    reflected_types = reflected_types && subject.type == VT_INT && match_starts_with_type(p);
    expect(p, '{', "'{' in match");
    uint32_t end = label(p);
    unsigned bool_cases = 0;
    const VNamedType *enumeration = enum_definition(subject.type);
    size_t base = enum_cases.count, covered = 0;
    if (enumeration) {
        size_t words = (enumeration->enum_count + 63) / 64;
        uint64_t *cases = cf_vec_reserve(enum_cases.data, &enum_cases.capacity, base + words, sizeof(*cases));
        if (!cases) cf_die(at, "V: cannot allocate enum match cases");
        enum_cases.data = cases;
        enum_cases.count = base + words;
        memset(cases + base, 0, words * sizeof(*cases));
    }
    bool terminates = true;
    while (kind(p) && kind(p) != '}' && kind(p) != V_ELSE) {
        uint32_t body = label(p), next = label(p);
        do {
            VToken start = token(p);
            VValue item = reflected_types ? constant(p, VT_INT, reflected_index(parse_type(p)))
                                         : typed_expression(p, 1, subject.type);
            if (take(p, V_INCLUSIVE)) {
                if (!integer_width(numeric_base(subject.type))) cf_die(start.line, "V: match ranges require an integer subject");
                VValue low = compare_match_pattern(p, CC_GE, subject, item, start.line);
                int upper_line = line(p);
                VValue upper = typed_expression(p, 1, subject.type);
                VValue high = compare_match_pattern(p, CC_LE, subject, upper, upper_line);
                uint16_t both = op(p, OP_AND, low.wire, high.wire);
                branch(p, OP_BRNZ, both, body);
            } else {
                VValue matches = compare_match_pattern(p, CC_EQ, subject, item, start.line);
                if (item.type == VT_BOOL && g_cf.nodes[item.wire].op == OP_CONST) {
                    /* Literal booleans alone make an exhaustive match. */
                    bool_cases |= g_cf.consts[g_cf.nodes[item.wire].imm] ? 1u : 2u;
                }
                if (enumeration && g_cf.nodes[item.wire].op == OP_CONST) {
                    int64_t value = g_cf.consts[g_cf.nodes[item.wire].imm];
                    for (size_t i = 0; i < enumeration->enum_count; i++) {
                        if (enum_members.data[enumeration->enum_first + i].value != value) continue;
                        uint64_t bit = UINT64_C(1) << (i % 64);
                        uint64_t *word = &enum_cases.data[base + i / 64];
                        covered += (*word & bit) == 0;
                        *word |= bit;
                        break;
                    }
                }
                branch(p, OP_BRNZ, matches.wire, body);
            }
        } while (take(p, ',') && kind(p) != '{');
        jump(p, next);
        mark(p, body);
        bool arm_terminates = block(p, join);
        terminates &= arm_terminates;
        if (!arm_terminates) jump(p, end);
        mark(p, next);
    }
    if (take(p, V_ELSE)) {
        terminates &= block(p, join);
    } else if (enumeration && covered == enumeration->enum_values) {
        failure_exit(p, "V panic: ", string_constant(p, "invalid enum value in match"));
        emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    } else if (bool_cases != 3) {
        cf_die(line(p), "V: match requires an exhaustive set of cases or else");
    }
    enum_cases.count = base;
    expect(p, '}', "'}' after match cases");
    if (fallback) p->lex = after;
    mark(p, end);
    return terminates;
}

static bool comptime_flag(VParser *p, VToken name) {
    const char *platform = v_target_platform();
    CfStr flag = name.text;
    if (cf_str_eq(flag, CF_STR_LIT("test"))) return p->tests;
    if (cf_str_eq(flag, CF_STR_LIT("threads"))) {
        for (uint16_t i = 0; i < p->program->file_count; i++) {
            VLexer lex = p->program->files[i].declarations;
            while (lex.token.kind) {
                if (lex.token.kind == V_SPAWN) return true;
                v_advance(&lex);
            }
        }
        return false;
    }
    if (cf_str_eq(flag, CF_STR_LIT("prod")) || cf_str_eq(flag, CF_STR_LIT("fast_math")) ||
        cf_str_eq(flag, CF_STR_LIT("debug")))
        return v_has_define(flag, current_module(p) == V_BUILTIN_NAMESPACE);
    if (cf_str_eq(flag, CF_STR_LIT("freestanding"))) return cf_target_dos32();
    if (cf_str_eq(flag, CF_STR_LIT("native"))) return g_cf.target_arch != ARCH_WASM;
    if (cf_str_eq(flag, CF_STR_LIT("wasm32"))) return g_cf.target_arch == ARCH_WASM;
    if (cf_str_eq(flag, CF_STR_LIT("glibc"))) {
#ifdef __GLIBC__
        return !strcmp(platform, "linux");
#else
        return false;
#endif
    }
    if (cf_str_eq(flag, CF_STR_LIT("sparc64"))) return false;
    if (cf_str_eq(flag, CF_STR_LIT("arm32"))) return g_cf.target_arch == ARCH_ARM32;
    if (cf_str_eq(flag, CF_STR_LIT("rv32")) || cf_str_eq(flag, CF_STR_LIT("riscv32"))) return g_cf.target_arch == ARCH_RV32;
    if (cf_str_eq(flag, CF_STR_LIT("rv64")) || cf_str_eq(flag, CF_STR_LIT("riscv64"))) return g_cf.target_arch == ARCH_RV64;
    if (cf_str_eq(flag, CF_STR_LIT("s390x"))) return g_cf.target_arch == ARCH_S390X;
    if (cf_str_eq(flag, CF_STR_LIT("js")) || cf_str_eq(flag, CF_STR_LIT("js_node")) ||
        cf_str_eq(flag, CF_STR_LIT("js_browser")) || cf_str_eq(flag, CF_STR_LIT("js_freestanding"))) return false;
    if (cf_str_eq(flag, CF_STR_LIT("cross")))
        return g_cf.target_os != HOST_OS || g_cf.target_arch != HOST_ARCH;
    if (cf_str_eq(flag, CF_STR_LIT("checked_unsafe")) || cf_str_eq(flag, CF_STR_LIT("gcboehm")) ||
        cf_str_eq(flag, CF_STR_LIT("vgc")) || cf_str_eq(flag, CF_STR_LIT("prealloc")) ||
        cf_str_eq(flag, CF_STR_LIT("autofree")) || cf_str_eq(flag, CF_STR_LIT("no_bounds_checking")) ||
        cf_str_eq(flag, CF_STR_LIT("syscalls")) ||
        cf_str_eq(flag, CF_STR_LIT("mingw")) || cf_str_eq(flag, CF_STR_LIT("mips64le")) ||
        cf_str_eq(flag, CF_STR_LIT("ppc64le")) || cf_str_eq(flag, CF_STR_LIT("loongarch64")) ||
        cf_str_eq(flag, CF_STR_LIT("tinyc")) || cf_str_eq(flag, CF_STR_LIT("msvc")) ||
        cf_str_eq(flag, CF_STR_LIT("clang")) || cf_str_eq(flag, CF_STR_LIT("gcc"))) return false;
    if (cf_str_eq(flag, CF_STR_LIT("i386"))) return cf_target_dos32();
    if (cf_str_eq(flag, CF_STR_LIT("x32"))) return cf_target_ilp32() || g_cf.target_arch == ARCH_WASM;
    if (cf_str_eq(flag, CF_STR_LIT("x64"))) return !cf_target_ilp32() && g_cf.target_arch != ARCH_WASM;
    if (cf_str_eq(flag, CF_STR_LIT("little_endian"))) return true;
    if (cf_str_eq(flag, CF_STR_LIT("big_endian"))) return false;
    if (cf_str_eq(flag, CF_STR_LIT("amd64"))) return g_cf.target_arch == ARCH_X64;
    if (cf_str_eq(flag, CF_STR_LIT("arm64")) || cf_str_eq(flag, CF_STR_LIT("aarch64"))) return g_cf.target_arch == ARCH_ARM64;
    if (cf_str_eq(flag, CF_STR_LIT("darwin"))) return !strcmp(platform, "macos") || !strcmp(platform, "ios");
    if (cf_str_eq(flag, CF_STR_LIT("bsd"))) return v_target_bsd();
    if (cf_str_eq(flag, CF_STR_LIT("posix")))
        return g_cf.target_arch != ARCH_WASM && strcmp(platform, "windows") != 0 && strcmp(platform, "msdos") != 0;
    int selected = v_platform_match(flag);
    if (selected >= 0) return selected;
    const VConstant *value = unqualified_constant(p, name, v_find_import(&p->program->files[p->file], flag, true));
    if (value && value->aliased_constant) value = &constants.data[value->aliased_constant - 1];
    if (value && underlying(value->type) == VT_BOOL && !runtime_constant(value))
        return value->value.integer != 0;
    cf_die(name.line, "V: unsupported compile-time flag '%.*s'", CF_STR_FMT(flag));
}

static CfPkgConfig *source_packages(VParser *p) {
    if (!p->packages) p->packages = cf_pkg_config_new();
    return p->packages;
}

#include "comptime_lowering.inc"

static void reflected_name(VParser *p, VType type, char *out, size_t capacity, int at, uint16_t scope) {
    if (!alias_type(type) && array_type(type)) {
        VArrayType array = array_of(type);
        int n = array.length ? snprintf(out, capacity, "[%u]", array.length) : snprintf(out, capacity, "[]");
        if (n < 0 || (size_t)n >= capacity) cf_die(at, "V: type name is too long");
        reflected_name(p, array.element, out + n, capacity - n, at, scope);
        return;
    }
    if (!alias_type(type) && pointer_type(type)) {
        const VPointerType *ptr = &pointer_types.data[type - VT_POINTER_BASE];
        if (ptr->depth >= capacity) cf_die(at, "V: type name is too long");
        memset(out, '&', ptr->depth);
        reflected_name(p, ptr->target, out + ptr->depth, capacity - ptr->depth, at, scope);
        return;
    }
    const VRecord *record = !alias_type(type) && record_type(type) ? record_of(type) : NULL;
    const char *name = type == VT_USIZE ? "u64" : type_name(type);
    uint16_t module = alias_type(type) ? alias_of(type)->module : record ? record->module : 0;
    bool qualify = module && module != scope && module < p->program->module_count;
    CfStr prefix = qualify ? p->program->modules[module].name : CF_STR_LIT("");
    bool generic = record && record->generic && record->bindings;
    int n = snprintf(out, capacity, "%.*s%s%.*s", CF_STR_FMT(prefix), qualify ? "." : "",
                     (int)(generic ? strcspn(name, "[") : strlen(name)), name);
    if (n < 0 || (size_t)n >= capacity) cf_die(at, "V: type name is too long");
    if (!generic) return;
    const VTypeBindings *bindings = &type_bindings.data[record->bindings - 1];
    size_t used = n;
    for (unsigned i = 0; i < bindings->params.count; i++) {
        if (used + (i ? 2 : 1) >= capacity) cf_die(at, "V: type name is too long");
        out[used++] = i ? ',' : '[';
        if (i) out[used++] = ' ';
        reflected_name(p, bindings->types[i], out + used, capacity - used, at, scope);
        used += strlen(out + used);
    }
    if (used + 2 > capacity) cf_die(at, "V: type name is too long");
    memcpy(out + used, "]", 2);
}

static VValue display_type_name(VParser *p, VType type, int at) {
    char name[4 * CF_IDENT_SIZE];
    reflected_name(p, type, name, sizeof(name), at, 0);
    return string_constant(p, name);
}

static VValue type_name_value(VParser *p, VType type, int at) {
    VType leaf = type;
    while (!alias_type(leaf) && (array_type(leaf) || map_type(leaf) || option_type(leaf))) {
        if (option_type(leaf)) {
            leaf = record_of(leaf)->fields[0].type;
            continue;
        }
        if (map_type(leaf)) leaf = record_of(leaf)->fields[1].type;
        leaf = array_of(leaf).element;
    }
    if (callback_type(leaf) && !alias_type(leaf)) return callback_string(p, type, at);
    char name[4 * CF_IDENT_SIZE];
    reflected_name(p, type, name, sizeof(name), at, current_module(p));
    return string_constant(p, name);
}

static VValue parse_typeof_name(VParser *p, int at) {
    VLexer start = p->lex;
    VType type = VT_VOID;
    VToken first = token(p);
    VLexer first_path = p->lex;
    v_advance(&first_path);
    bool simple = first.kind == V_NAME && first_path.token.kind == ')';
    const VComptimeField *binding = first.kind == V_NAME ? find_comptime_binding(p, first.text) : NULL;
    bool function_address = first.kind == '&' && peek(p) == V_NAME;
    bool cast = first.kind == V_NAME && peek(p) == '(' && builtin_type(first);
    if (kind(p) == V_NAME && peek(p) == '[' && cf_str_eq(token(p).text, CF_STR_LIT("typeof"))) {
        v_advance(&p->lex);
        VType source = reflected_type_argument(p);
        expect(p, '.', "'.' before typeof property");
        VToken property = expect(p, V_NAME, "a typeof property");
        if (array_type(source) && cf_str_eq(property.text, CF_STR_LIT("element_type")))
            type = array_of(source).element;
        else if (map_type(source) && (cf_str_eq(property.text, CF_STR_LIT("key_type")) ||
                                     cf_str_eq(property.text, CF_STR_LIT("value_type"))))
            type = array_of(record_of(source)->fields[property.text.ptr[0] == 'v'].type).element;
        else type = reflected_property(p, source, property).type;
    } else if (peek(p) == '(' && cf_str_eq(first.text, CF_STR_LIT("typeof"))) {
        v_advance(&p->lex);
        v_advance(&p->lex);
        type = parse_typeof_name(p, at).type;
    } else if (simple && bound_type(p, first.text)) {
        type = bound_type(p, first.text);
        v_advance(&p->lex);
    } else if (simple && binding && !binding->field) {
        type = record_tag(binding_record_type(p, binding, at));
        v_advance(&p->lex);
    } else if (kind(p) == V_NAME && (find_comptime_field(p, token(p).text) ||
        (peek(p) == '.' && bound_type(p, token(p).text)))) {
        type = comptime_match_subject(p);
    } else {
        VLexer operand = p->lex;
        type = inference_expression(p, &operand, 1, 0).type;
        p->lex = operand;
    }
    if (!type) cf_die(at, "V: cannot infer the typeof operand");
    expect(p, ')', "')' after typeof operand");
    int id = simple && p->core ? find_local(p, first.text) : -1;
    if (id >= 0) {
        const VFunction *fn = &functions[p->core - g_cf.cores];
        int param = id - indirect_result(fn->result);
        bool parameter = param >= 0 && param < fn->param_count;
        bool mutable = parameter && parameter_bit(fn->mutable_params, param);
        if (option_type(type) && p->narrowing &&
            find_narrowing(p->narrowing, read_slot(p, type, id).wire, false))
            type = record_of(type)->fields[0].type;
        if (interface_type(type)) {
            VType narrowed = narrowed_local_type(p->narrowing, id);
            if (narrowed) type = record_type(narrowed) ? typed_pointer_tag(narrowed, 1, at) : narrowed;
        }
        /* A mutable option borrows its payload, so the reference marker
         * follows the option marker until a guard unwraps it. */
        const char *format = NULL;
        VType payload = type;
        if (parameter && fn->variadic && param + 1 == fn->param_count && array_type(type)) {
            format = "...%s";
            payload = array_of(type).element;
        } else if (mutable && (record_type(type) || array_type(type) || option_type(fn->params[param]))) {
            format = option_type(type) ? "?&%s" : "&%s";
            if (option_type(type)) payload = record_of(type)->fields[0].type;
        }
        if (format) {
            VLexer prop = p->lex;
            if (prop.token.kind == '.') v_advance(&prop);
            if (kind(p) != '.' || cf_str_eq(prop.token.text, CF_STR_LIT("name"))) {
                if (take(p, '.')) v_advance(&p->lex);
                return format_string(p, format, (VValue[4]){[3] = type_name_value(p, payload, at)}, 4, at);
            }
        }
    }
    if (!take(p, '.')) {
        VType target = single_pointer_target(type);
        if (sum_type(target) && !option_type(target)) {
            p->lex = start;
            VValue pointer = expression(p, 1);
            expect(p, ')', "')' after typeof operand");
            uint32_t missing = label(p), done = label(p);
            VJoin join = {.slot = WIRE_NONE};
            branch(p, OP_BRZ, pointer.wire, missing);
            pointer.type = target;
            store_join_value(p, &join, dynamic_type_name(p, pointer, at), at);
            jump(p, done);
            mark(p, missing);
            VValue name = type_name_value(p, target, at);
            store_join_value(p, &join, format_string(p, "unknown %s", (VValue[4]){[3] = name}, 4, at), at);
            mark(p, done);
            return join_value(p, join);
        }
        if (id >= 0 && (sum_type(type) || interface_type(type))) return dynamic_type_name(p, local_value(p, id), at);
        return type_name_value(p, type, at);
    }
    VToken property = expect(p, V_NAME, "a typeof property");
    if (function_address && callback_type(single_pointer_target(type))) type = single_pointer_target(type);
    if (function_address && callback_type(type) && cf_str_eq(property.text, CF_STR_LIT("name")))
        return format_string(p, "&%s", (VValue[4]){[3] = callback_string(p, type, at)}, 4, at);
    if (cast && builtin_type(first) == type && cf_str_eq(property.text, CF_STR_LIT("name")))
        return literal(p, v_store_string_text(first.text, at));
    return reflected_property(p, type, property);
}

static bool guarded_comptime_condition(VParser *p, int min_prec, VSchemaGuard *guard) {
    enter(p);
    bool value;
    if (take(p, '!')) {
        value = !guarded_comptime_condition(p, 3, guard);
    } else if (take(p, '(')) {
        value = guarded_comptime_condition(p, 1, guard);
        expect(p, ')', "')' after compile-time condition");
    } else if (kind(p) == V_TRUE || kind(p) == V_FALSE) {
        value = take(p, V_TRUE);
        if (!value) take(p, V_FALSE);
    } else if (kind(p) == V_NAME && peek(p) == '(' && cf_str_eq(token(p).text, CF_STR_LIT("sizeof"))) {
        VStaticValue size = parse_static_expression(p, CF_STR_LIT("sizeof condition"), precedence(V_AND) + 1);
        value = comptime_integer_comparison(p, size);
    } else if (comptime_string_token(kind(p)) || kind(p) == V_CT_DEFINE ||
               kind(p) == V_INTEGER || kind(p) == V_STRING ||
               (kind(p) == V_NAME && static_comparison(peek(p)))) {
        value = comptime_scalar_condition(p, comptime_scalar(p));
    } else if (take(p, V_CT_PKGCONFIG)) {
        if (cf_safe_enabled()) cf_die(0, "--safe: V pkgconfig is unavailable");
        expect(p, '(', "'(' after $pkgconfig");
        VToken query = expect(p, V_STRING, "a pkg-config query string");
        expect(p, ')', "')' after the pkg-config query");
        char *package = strndup(query.text.ptr + 1, query.text.len - 2);
        if (!package) cf_die(query.line, "V: cannot allocate a pkg-config query");
        value = cf_pkg_config_query(source_packages(p), package, 0);
        free(package);
    } else {
        VToken flag = expect(p, V_NAME, "a compile-time flag");
        if (kind(p) == V_IS || kind(p) == V_NOT_IS || kind(p) == '.' || kind(p) == V_IN ||
            kind(p) == V_NOT_IN || (kind(p) == '[' && cf_str_eq(flag.text, CF_STR_LIT("typeof"))))
            value = comptime_type_condition(p, flag, guard);
        else
            value = take(p, '?') ? v_has_define(flag.text, current_module(p) == V_BUILTIN_NAMESPACE)
                                 : comptime_flag(p, flag);
    }
    for (int prec; (prec = kind(p) == V_OR ? 1 : kind(p) == V_AND ? 2 : 0) >= min_prec;) {
        v_advance(&p->lex);
        VSchemaGuard right = {0};
        bool rhs = guarded_comptime_condition(p, prec + 1, &right);
        value = prec == 1 ? value || rhs : value && rhs;
        /* Both operands must establish the guard on a successful AND or
         * a failed OR. The other outcomes do not imply either operand. */
        if (value != (prec == 2)) *guard = (VSchemaGuard){0};
        else if (right.binding) *guard = right;
    }
    p->depth--;
    return value;
}

static bool comptime_condition(VParser *p, int min_prec) {
    VSchemaGuard guard = {0};
    return guarded_comptime_condition(p, min_prec, &guard);
}

static bool comptime_control(VParser *p, VJoin *join, bool file_scope) {
    enter(p);
    VSchemaGuard guard = {0};
    bool chosen = false, terminates = false, otherwise = false;
    for (;;) {
        if (!otherwise) guard = (VSchemaGuard){0};
        bool enabled = otherwise || guarded_comptime_condition(p, 1, &guard);
        if (kind(p) != '{') cf_die(line(p), "V: expected a compile-time branch body");
        if (!chosen && enabled) {
            chosen = true;
            const VComptimeField *outer = p->comptime_field;
            VComptimeField narrowed;
            if (guard.binding) {
                narrowed = *guard.binding;
                narrowed.schema = guard.schema;
                narrowed.outer = outer;
                p->comptime_field = &narrowed;
            }
            terminates = comptime_branch(p, join, file_scope);
            p->comptime_field = outer;
        } else {
            skip_block(&p->lex);
        }
        if (otherwise || !take(p, V_CT_ELSE)) break;
        otherwise = !take(p, V_CT_IF);
    }
    if (join && !chosen) cf_die(line(p), "V: no selected branch in compile-time expression");
    p->depth--;
    return terminates;
}

static bool c_for_header(VLexer lex) {
    unsigned parens = 0, brackets = 0;
    while (lex.token.kind) {
        switch (lex.token.kind) {
        case '(': parens++; break;
        case ')': if (parens) parens--; break;
        case '[': brackets++; break;
        case ']': if (brackets) brackets--; break;
        case ';': if (!parens && !brackets) return true; break;
        case V_FN:
            v_advance(&lex);
            while (lex.token.kind && lex.token.kind != '{' && lex.token.kind != ';')
                v_advance(&lex);
            if (lex.token.kind == '{' && !v_skip_group(&lex, '{')) return false;
            continue;
        case V_UNSAFE:
            v_advance(&lex);
            if (lex.token.kind == '{' && !v_skip_group(&lex, '{')) return false;
            continue;
        case '{': if (!parens && !brackets) return false; break;
        }
        v_advance(&lex);
    }
    return false;
}

static bool iterable_header(VLexer lex) {
    if (lex.token.kind == V_MUT) v_advance(&lex);
    if (lex.token.kind != V_NAME) return false;
    v_advance(&lex);
    if (lex.token.kind == ',') {
        v_advance(&lex);
        if (lex.token.kind == V_MUT) v_advance(&lex);
        if (lex.token.kind != V_NAME) return false;
        v_advance(&lex);
    }
    return lex.token.kind == V_IN;
}

static void for_clause(VParser *p, VAssignment context) {
    if (assignment_start(p)) assignment(p, context);
    else if (kind(p) == V_NAME && peek(p) == '(') (void)expression(p, 1);
    else cf_die(line(p), "V: expected an assignment, update or call in the for clause");
}

static void emit_iterator_loop(VParser *p, VLoop *loop, VValue source, VToken index, VToken item, bool mutable, int at) {
    VToken next = {.text = CF_STR_LIT("next"), .kind = V_NAME, .line = at};
    int method = find_method(p, source, next, true);
    const VFunction *function = &functions[method];
    VType result = function->result;
    if (function->param_count != 1 || !option_type(result) || function->inactive)
        cf_die(at, "V: an iterator needs an active next() method returning an option");

    /* A value iterator advances a private copy, even when the source is a local. */
    VValue receiver = snapshot_record(p, source);
    receiver.type = function->params[0];
    uint16_t counter = WIRE_NONE;
    if (index.kind && !cf_str_eq(index.text, CF_STR_LIT("_"))) {
        counter = bind_local(p, index, VT_INT, false, true);
        write_slot(p, counter, constant(p, VT_INT, 0));
    }
    uint32_t head = label(p);
    mark(p, head);
    VValue option = invoke_function(p, method, &receiver, at);
    branch(p, OP_BRZ, load_field(p, option, &sum_tag_field).wire, loop->end);
    if (!cf_str_eq(item.text, CF_STR_LIT("_")))
        bind_value(p, item, mutable, load_field(p, option, &record_of(result)->fields[0]), true);
    block(p, NULL);
    mark(p, loop->step);
    if (counter != WIRE_NONE) {
        VValue current = read_slot(p, VT_INT, counter);
        write_slot(p, counter, int_op(p, OP_ADD, current, constant(p, VT_INT, 1)));
    }
    jump(p, head);
}

/* A plain map read has an internal search loop and a missing-key branch.
 * Allow those only for a single update with a simple key. */
static bool range_map_update(VParser *p, VLexer body) {
    v_advance(&body); /* { */
    if (body.token.kind != V_NAME) return false;
    v_advance(&body);
    if (body.token.kind != V_ADD_ASSIGN && body.token.kind != V_SUB_ASSIGN) return false;
    v_advance(&body);
    if (body.token.kind != V_NAME) return false;
    int map = find_local(p, body.token.text);
    if (map < 0 || !map_type(p->locals[map].type)) return false;
    v_advance(&body);
    if (body.token.kind != '[') return false;
    v_advance(&body);
    if (body.token.kind != V_NAME && body.token.kind != V_STRING && body.token.kind != V_INTEGER) return false;
    v_advance(&body);
    if (body.token.kind != ']') return false;
    v_advance(&body);
    if (body.token.kind == ';') v_advance(&body);
    return body.token.kind == '}';
}

/* The range comparison already skips empty ranges. Keep the ordinary RHS
 * lowering, including coercions, field offsets and missing map keys. For a
 * single integer update its low bits are the same whether we narrow after
 * each addition or once after multiplying by the trip count. */
static bool fold_range_update(VParser *p, VLexer body, uint32_t begin, uint16_t slots,
                              uint16_t counter, VValue first, VValue last) {
    int slot = cf_ir_range_accumulator(begin, counter);
    if (slot < 0) return false;
    int acc = p->local;
    while (acc >= 0 && acc != slot) acc = p->locals[acc].previous;
    if (acc < 0) return false;
    const VLocal *local = &p->locals[acc];
    VType type = local->type;
    if (!local->mutable || local->scalar_offset || local->element_ref || local->shared ||
        (type != VT_INT && type != VT_I32 && type != VT_U32 && type != VT_I64 && type != VT_USIZE)) return false;

    uint8_t extension = integer_width(type) == 32 ? (type == VT_U32 ? OP_UXTW : OP_SXTW) : OP_NOP;
    uint16_t result = cf_ir_fold_range_update(begin, acc, counter, first.wire, last.wire, extension,
                                               range_map_update(p, body) ? slots : WIRE_NONE);
    if (result == WIRE_NONE) return false;
    write_slot(p, acc, normalize_register(p, (VValue){.type = type, .wire = result}));
    return true;
}

static void emit_iteration(VParser *p, VLoop *loop) {
    bool mutable = take(p, V_MUT);
    VToken item = expect(p, V_NAME, "an iteration variable");
    VToken index = {0};
    if (take(p, ',')) {
        if (mutable) cf_die(item.line, "V: an iteration key cannot be mutable");
        index = item;
        mutable = take(p, V_MUT);
        item = expect(p, V_NAME, "an iteration value");
    }
    expect(p, V_IN, "'in'");
    int at = line(p);
    VLexer iterable = p->lex;
    while (iterable.token.kind == '(') v_advance(&iterable);
    int binding = iterable.token.kind == V_NAME ? find_local(p, iterable.token.text) : -1;
    /* In 'for x in &items' the reference is scoped to the loop. Use the
     * existing array descriptor instead of taking an escaping address. */
    bool by_reference = false;
    if (kind(p) == '&' && peek(p) == V_NAME) {
        VLexer name = p->lex;
        v_advance(&name);
        int local = find_local(p, name.token.text);
        v_advance(&name);
        by_reference = local >= 0 && array_type(p->locals[local].type) && name.token.kind == '{';
        if (by_reference) v_advance(&p->lex);
    }
    VValue source = expression(p, 1);
    VValue optional = {0};
    if (option_type(source.type) && array_type(record_of(source.type)->fields[0].type)) {
        optional = source;
        branch(p, OP_BRZ, load_field(p, optional, &sum_tag_field).wire, loop->end);
        source = load_option_payload(p, optional);
        source.writable = optional.writable;
    }
    VType array = array_pointer_target(source.type);
    if (array) {
        guard_or_panic(p, source.wire, "nil array reference");
        source.type = array;
    }
    VType map = map_pointer_target(source.type);
    if (map) source = read_map_reference(p, source, map);
    VValue keys = {0}, owner = {0};
    bool reference_values = array || by_reference, copy_values = false;
    if (array && binding >= 0 && p->locals[binding].element_ref && p->locals[binding].mutable)
        reference_values = false;
    if (map_type(source.type)) {
        if (!index.kind) cf_die(at, "V: map iteration requires a key and a value");
        const VRecord *record = record_of(source.type);
        keys = load_field(p, source, &record->fields[0]);
        VValue values = load_field(p, source, &record->fields[1]);
        VType value_type = array_of(values.type).element;
        bool mutable_parameter = binding >= 0 && p->locals[binding].element_ref &&
                                 map_pointer_target(p->locals[binding].type) == map;
        reference_values = map && !mutable_parameter;
        if (mutable && array_type(value_type)) owner = map_allocation_owner(p, source);
        values.writable = source.writable;
        source = values;
    }
    /* Referenced containers expose element addresses, except for pointers
     * and options, which are already complete iteration values. */
    if (reference_values && array_type(source.type)) {
        VType element = array_of(source.type).element;
        if (pointer_type(element) || option_type(element)) {
            reference_values = false;
            copy_values = true;
        }
    }
    VValue first, last;
    VType counter_type = VT_INT;
    bool range = take(p, V_RANGE);
    bool references = array_type(source.type) && record_type(single_pointer_target(array_of(source.type).element));
    if (!range && record_type(source.type)) {
        emit_iterator_loop(p, loop, source, index, item, mutable, at);
        return;
    }
    /* Iteration through references mutates the pointee, even when the
     * expression providing the container is not itself assignable. */
    if (mutable && !source.writable && array_type(source.type) && interface_type(array_of(source.type).element))
        copy_values = true;
    if (mutable && !reference_values && !copy_values &&
        (range || !array_type(source.type) || (!source.writable && !references)))
        cf_die(at, "V: mutable iteration requires a mutable array or map");
    if (mutable && !reference_values && source.array_binding && array_type(array_of(source.type).element)) {
        VValue binding = {.type = source.type, .wire = source.array_binding - 1};
        owner = array_binding_owner(p, binding);
    }
    if (range) {
        if (index.kind) cf_die(index.line, "V: range loop cannot declare an index variable");
        first = source;
        last = expression(p, 1);
        VType low = numeric_base(first.type), high = numeric_base(last.type);
        unsigned low_width = integer_width(low), high_width = integer_width(high);
        if ((!low_width && !int128_type(low)) || (!high_width && !int128_type(high)))
            cf_die(at, "V: range loop bounds must be integers");
        if (int128_type(low) || int128_type(high)) {
            counter_type = int128_type(low) ? first.type : last.type;
            first = coerce(p, counter_type, first, at, false);
            last = coerce(p, counter_type, last, at, false);
        } else {
            counter_type = first.type;
            last.type = high == VT_USIZE ? VT_USIZE : VT_I64;
            unsigned low_bits = low_width - !unsigned_integer(low);
            unsigned high_bits = high_width - !unsigned_integer(high);
            if (high_bits > low_bits) {
                uint64_t max = (UINT64_C(1) << low_bits) - 1;
                VValue bound = constant(p, VT_I64, (int64_t)max);
                guard_or_panic(p, compare_integers(p, CC_LE, last, bound).wire, "V range upper bound overflows its counter");
            }
        }
    } else {
        first = constant(p, VT_INT, 0);
        last = collection_length(p, source, at);
    }
    VToken counter_name = range ? item : keys.type ? (VToken){0} : index;
    uint16_t counter = counter_name.kind && !cf_str_eq(counter_name.text, CF_STR_LIT("_")) ?
                       bind_local(p, counter_name, counter_type, false, true) : typed_slot(p, counter_type);
    if (range && counter_type == VT_INT && last.type == VT_I64 && p->local == counter &&
        g_cf.nodes[first.wire].op == OP_CONST && g_cf.nodes[last.wire].op == OP_CONST) {
        p->locals[counter].range_start = first.wire + 1;
        p->locals[counter].range_end = last.wire + 1;
    }
    write_slot(p, counter, first);
    uint32_t head = label(p);
    mark(p, head);
    if (optional.type) {
        branch(p, OP_BRZ, load_field(p, optional, &sum_tag_field).wire, loop->end);
        source = load_option_payload(p, optional);
        last = collection_length(p, source, at);
    }
    VValue current = read_slot(p, counter_type, counter);
    VValue test;
    if (int128_type(counter_type)) {
        test = int128_compare(p, CC_LT, current, last);
    } else if (range) {
        current.type = underlying(counter_type) == VT_USIZE ? VT_USIZE : VT_I64;
        test = compare_integers(p, CC_LT, current, last);
    } else {
        test = compare(p, CC_LT, current, last);
    }
    branch(p, OP_BRZ, test.wire, loop->end);
    if (keys.type && !cf_str_eq(index.text, CF_STR_LIT("_")))
        bind_value(p, index, false, load_element(p, keys, current), true);
    if (!range && !cf_str_eq(item.text, CF_STR_LIT("_"))) {
        if (reference_values) {
            VType element = array_of(source.type).element;
            VValue address = array_type(element) ? load_element(p, source, current) : element_address(p, source, current);
            address.type = typed_pointer_tag(element, 1, at);
            bind_value(p, item, mutable, address, true);
        } else if (mutable && (!references || source.writable) && !copy_values) {
            uint16_t element = bind_local(p, item, VT_POINTER, true, true);
            p->locals[element].type = array_of(source.type).element;
            p->locals[element].element_ref = true;
            p->locals[element].iteration_ref = true;
            /* A mutable map iteration variable already denotes the stored entry. */
            if (keys.type && map_type(p->locals[element].type)) p->locals[element].addressable_record = true;
            if (owner.type) p->locals[element].element_owner = owner.wire + 1;
            write_slot(p, element, element_address(p, source, current));
        } else {
            bind_value(p, item, mutable, load_element(p, source, current), true);
            if (mutable && references) p->locals[p->local].iteration_ref = true;
        }
    }
    VLexer body = p->lex;
    uint32_t begin = g_cf.node_count;
    uint16_t slots = p->core->num_locals;
    block(p, NULL);
    if (range && !int128_type(counter_type) && fold_range_update(p, body, begin, slots, counter, first, last)) return;
    mark(p, loop->step);
    current = read_slot(p, underlying(counter_type), counter);
    VValue one = constant(p, VT_INT, 1);
    write_slot(p, counter, int128_type(counter_type) ? int128_binary(p, OP_ADD, current, one, at)
                                                   : numeric_op(p, OP_ADD, current, one, at));
    jump(p, head);
}

static bool for_counter_operand(VLexer operand, const char *end, CfStr name) {
    unsigned parens = 0;
    while (operand.token.kind == '(') {
        parens++;
        v_advance(&operand);
    }
    if (operand.token.kind != V_NAME || !cf_str_eq(operand.token.text, name)) return false;
    v_advance(&operand);
    while (parens) {
        if (operand.token.kind != ')') return false;
        v_advance(&operand);
        parens--;
    }
    return operand.token.text.ptr == end;
}

static void guard_unsigned_for_step(VParser *p, VLexer condition, const char *end, uint32_t finish) {
    if (kind(p) != V_NAME || (peek(p) != V_INC && peek(p) != V_DEC)) return;
    VToken counter = token(p);
    int local = find_local(p, counter.text);
    if (local < 0 || enum_type(p->locals[local].type)) return;
    VType type = underlying(p->locals[local].type);
    if (!unsigned_integer(type)) return;
    VLexer step = p->lex;
    v_advance(&step);
    bool increment = step.token.kind == V_INC;
    v_advance(&step);
    if (step.token.kind != '{') return;

    /* Guard only a single top-level inclusive comparison. */
    VToken comparison = {0};
    VLexer right = {0};
    for (VLexer part = condition; part.token.kind && part.token.text.ptr < end;) {
        int k = part.token.kind;
        if (k == '(' || k == '[' || k == '{') {
            if (!v_skip_group(&part, k)) return;
        } else {
            VToken op = part.token;
            v_advance(&part);
            int prec = precedence(k);
            if (!prec || prec > 3) continue;
            if (comparison.kind || (k != V_LE && k != V_GE)) return;
            comparison = op;
            right = part;
        }
    }
    if (!comparison.kind) return;
    bool counter_on_left = (comparison.kind == V_LE) == increment;
    if (!(counter_on_left ? for_counter_operand(condition, comparison.text.ptr, counter.text)
                         : for_counter_operand(right, end, counter.text))) return;

    /* Check the post clause so a continue at the boundary also exits. */
    int64_t limit = increment ? (int64_t)(UINT64_MAX >> (64 - integer_width(type))) : 0;
    VValue value = local_value(p, local);
    branch(p, OP_BRNZ, compare(p, CC_EQ, value, constant(p, type, limit)).wire, finish);
}

static bool select_statement(VParser *p, bool looping);

static bool emit_for(VParser *p, CfStr name) {
    int locals = p->local;
    uint32_t outer = p->narrowing, guard = 0;
    VLoop loop = {.outer = p->loop, .name = name, .step = label(p), .end = label(p),
                  .defer_base = p->defer_count};
    for (VLoop *outer = loop.outer; name.len && outer; outer = outer->outer)
        if (cf_str_eq(name, outer->name)) cf_die(line(p), "V: duplicate loop label");
    p->loop = &loop;
    bool infinite = false;
    if (c_for_header(p->lex)) {
        if (kind(p) != ';') for_clause(p, V_FOR_INIT);
        expect(p, ';', "';' after for initializer");
        uint32_t head = label(p), body = label(p);
        mark(p, head);
        VLexer condition_start = p->lex;
        infinite = kind(p) == ';';
        if (!infinite) {
            VValue test = condition(p);
            branch(p, OP_BRZ, test.wire, loop.end);
            guard = test.narrow_if_true;
        }
        VToken condition_end = expect(p, ';', "';' after for condition");
        jump(p, body);
        mark(p, loop.step);
        if (!infinite) guard_unsigned_for_step(p, condition_start, condition_end.text.ptr, loop.end);
        if (kind(p) != '{') do {
            for_clause(p, V_FOR_POST);
        } while (take(p, ','));
        jump(p, head);
        mark(p, body);
        p->narrowing = join_narrowing(guard, outer, line(p));
        if (!block(p, NULL)) jump(p, loop.step);
    } else if (iterable_header(p->lex)) {
        emit_iteration(p, &loop);
    } else {
        mark(p, loop.step);
        infinite = kind(p) == '{';
        if (select_start(p)) select_statement(p, true);
        else if (!infinite) {
            VValue test = condition(p);
            branch(p, OP_BRZ, test.wire, loop.end);
            guard = test.narrow_if_true;
        }
        p->narrowing = join_narrowing(guard, outer, line(p));
        if (!block(p, NULL)) jump(p, loop.step);
    }
    mark(p, loop.end);
    p->narrowing = outer;
    p->loop = loop.outer;
    p->local = locals;
    return infinite && !loop.has_break;
}

static void loop_jump(VParser *p, VToken keyword) {
    VLoop *loop = p->loop;
    if (kind(p) == V_NAME && line(p) == keyword.line) {
        VToken name = expect(p, V_NAME, "a loop label");
        while (loop && !cf_str_eq(loop->name, name.text)) loop = loop->outer;
        if (!loop) cf_die(name.line, "V: unknown loop label '%.*s'", CF_STR_FMT(name.text));
    }
    if (!loop) cf_die(keyword.line, "V: break and continue require an enclosing for loop");
    bool is_break = keyword.kind == V_BREAK;
    if (is_break) loop->has_break = true;
    emit_defers(p, loop->defer_base);
    jump(p, is_break ? loop->end : loop->step);
}

static VLabel *goto_label(VParser *p, VToken name) {
    for (unsigned i = 0; i < p->label_count; i++)
        if (cf_str_eq(p->labels[i].name.text, name.text)) return &p->labels[i];
    if (p->label_count == MAX_LOCALS) cf_die(name.line, "V: too many named labels");
    VLabel *entry = &p->labels[p->label_count++];
    *entry = (VLabel){.name = name, .label = label(p)};
    return entry;
}

static void exit_statement(VParser *p) {
    VToken callee = expect(p, V_NAME, "a terminating call");
    bool panic = cf_str_eq(callee.text, CF_STR_LIT("panic"));
    expect(p, '(', "'('");
    VValue value = expression(p, 1);
    if (panic && underlying(value.type) == VT_ERROR) value = error_string(p, value, callee.line);
    require_type(callee.line, panic ? VT_STRING : VT_INT, value);
    expect(p, ')', "')'");
    if (panic) failure_exit(p, "V panic: ", value);
    else exit_program(p, value);
    emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
}

static void assert_statement(VParser *p, int at) {
    VValue test = condition(p);
    uint32_t ok = label(p);
    branch(p, OP_BRNZ, test.wire, ok);
    if (take(p, ',')) {
        VValue message = typed_expression(p, 1, VT_STRING);
        if (!message.terminates) failure_exit(p, "", coerce(p, VT_STRING, message, at, false));
    } else {
        char text[64];
        snprintf(text, sizeof(text), "V: assertion failed at line %d", at);
        failure_exit(p, "", string_constant(p, text));
    }
    mark(p, ok);
    if (test.narrow_if_true) {
        const VNarrowing *fact = &narrowing.data[test.narrow_if_true - 1];
        if (fact->interface_check || record_type(fact->target))
            p->narrowing = join_narrowing(test.narrow_if_true, p->narrowing, at);
    }
}

static void initialize_static_record(VType type, uint32_t offset, VStaticValue initial, int at);

static void initialize_static_array(VType element, uint32_t offset, VStaticValue initial, int at) {
    VType base = underlying(element);
    bool record = comptime_struct_type(base);
    if (!record && !c_abi_scalar(base))
        cf_die(at, "V: unsupported static array element type '%s'", type_name(element));
    uint32_t stride = element_stride(element);
    for (uint32_t i = 0; i < initial.count; i++) {
        VStaticValue item = array_constants.data[initial.first + (initial.repeated ? 0 : i)];
        if (record) {
            initialize_static_record(base, offset + i * stride, item, at);
        } else {
            if (!item.type && enum_type(element)) item.value.integer = enum_default_value(element);
            initialize_scalar_storage(base, offset + i * stride, item.value);
        }
    }
}

static void initialize_static_record(VType type, uint32_t offset, VStaticValue initial, int at) {
    if (int128_type(type)) {
        initialize_scalar_storage(VT_USIZE, offset, (VScalar){.integer = (int64_t)initial.value.wide});
        initialize_scalar_storage(VT_USIZE, offset + 8, (VScalar){.integer = (int64_t)(initial.value.wide >> 64)});
        return;
    }
    const VRecord *record = record_of(type);
    for (uint32_t i = 0; i < record->field_count; i++) {
        const VField *field = &record->fields[i];
        VStaticValue member = initial.type ? array_constants.data[initial.first + i] : (VStaticValue){0};
        VType base = underlying(field->type);
        uint32_t address = offset + field->offset;
        if (!member.type && field->default_expression)
            cf_die(at, "V: static struct fields require constant defaults");
        if (field->inline_array) {
            initialize_static_array(array_of(base).element, address, member, at);
        } else if (comptime_struct_type(base)) {
            initialize_static_record(base, address, member, at);
        } else if (c_abi_scalar(base) || c_pointer(base)) {
            VScalar value = member.type ? member.value : field->initial;
            if (!member.type && !field->has_default && enum_type(field->type))
                value.integer = enum_default_value(field->type);
            initialize_scalar_storage(base, address, value);
        } else {
            cf_die(at, "V: unsupported static struct field type '%s'", type_name(field->type));
        }
    }
}

static uint32_t static_local_storage(VParser *p, VToken name, VStaticValue initial) {
    uint32_t core = (uint32_t)(p->core - g_cf.cores);
    if (functions[core].string_abi_variant == core && core) {
        for (uint32_t i = 0; i < core; i++) {
            if (functions[i].string_abi_variant == core) { core = i; break; }
        }
    }
    const VField *field = p->comptime_field ? p->comptime_field->field : NULL;
    for (size_t i = 0; i < static_locals.count; i++) {
        const VStaticLocal *entry = &static_locals.data[i];
        if (entry->core == core && entry->site == name.text.ptr && entry->field == field) return entry->offset;
    }
    VStaticLocal *data = V_RESERVE(static_locals, static_locals.count + 1, name.line, "V: cannot collect static locals");
    bool record = record_type(initial.type);
    uint32_t size = array_type(initial.type) ? V_ARRAY_HEADER : record ? record_of(initial.type)->size : cf_type_size(abi_type(initial.type));
    uint32_t offset = reserve_global_storage(initial.type, size, name.line);
    if (record) initialize_static_record(initial.type, offset, initial, name.line);
    else if (!array_type(initial.type)) initialize_scalar_storage(underlying(initial.type), offset, initial.value);
    data[static_locals.count++] = (VStaticLocal){name.text.ptr, field, core, offset};
    return offset;
}

static void declare_static_local(VParser *p) {
    bool mutable = take(p, V_MUT);
    VToken keyword = expect(p, V_NAME, "'static'");
    if (!p->unsafe) cf_die(keyword.line, "V: a static local requires unsafe");
    VToken name = expect(p, V_NAME, "a static local name");
    expect(p, V_DECLARE, "':=' after static local name");
    VStaticValue initial;
    if (kind(p) == '&' || kind(p) == V_AND) {
        initial = (VStaticValue){.type = parse_type(p)};
        expect(p, '(', "'(' after static reference type");
        VToken nil = expect(p, V_NAME, "'nil' as a static reference initializer");
        if (!cf_str_eq(nil.text, CF_STR_LIT("nil"))) cf_die(nil.line, "V: expected a nil static reference initializer");
        expect(p, ')', "')' after static reference initializer");
    } else {
        initial = parse_static_value(p, name.text);
    }
    bool record = comptime_struct_type(initial.type);
    bool array = array_type(initial.type) && !array_of(initial.type).length && !initial.count;
    if (!array && !record && (!initial.type || callback_type(initial.type) || !c_abi_type(initial.type)))
        cf_die(name.line, "V: unsupported static local type '%s'", type_name(initial.type));
    uint32_t offset = static_local_storage(p, name, initial);
    uint16_t slot = add_local(p, name, initial.type, mutable);
    p->locals[slot].element_ref = !array;
    p->locals[slot].borrowed_array = array;
    p->locals[slot].addressable_record = record;
    p->locals[slot].stable_record = record;
    VValue address = {.type = VT_POINTER,
        .wire = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, offset)};
    if (array) init_array_owner(p, address, application_allocations(p, name.line));
    write_slot(p, slot, address);
}

#include "spawn_lowering.inc"
#include "select_lowering.inc"

static void local_struct_declaration(VParser *p);

static bool discard_expression(VParser *p) {
    unsigned outer = p->discard_expression_depth;
    p->discard_expression_depth = p->depth + 1;
    VValue discarded = expression(p, 1);
    p->discard_expression_depth = outer;
    return discarded.terminates;
}

/* ---- V asm statements (x86-64) -------------------------------------------
 * Grammar: asm [volatile] amd64 { template ; outputs ; inputs ; clobbers }
 * Template operands name bindings from the clauses (bare identifiers).
 * Lowering reuses the C inline-asm machinery: inputs are parked in frame
 * slots and staged into pinned physical registers (OP_X86_ASM_STAGE),
 * template instructions are encoded with cf_x64_asm_encode and emitted as
 * OP_ASM_BYTES, outputs are stored back (OP_X86_ASM_STORE). Intel-syntax
 * template operands are reversed into the encoder's AT&T operand order. */
typedef struct { VToken tok; bool nl; } VAsmTok;
typedef struct {
    CfStr name;
    VToken name_tok;
    VType type;
    bool output, also_input, is_memory, is_flags, fixed;
    CfStr flags_cond;
    uint8_t reg;
    uint32_t size;
    VValue value;   /* input value, or address value for memory operands */
    VValue parked;
    int local;
} VAsmOperand;

static bool asm_reg_number(CfStr name, uint8_t *reg, uint8_t *size) {
    static const struct { const char *name; uint8_t reg, size; } regs[] = {
        {"rax",0,3},{"eax",0,0},{"ax",0,2},{"al",0,1},
        {"rcx",1,3},{"ecx",1,0},{"cx",1,2},{"cl",1,1},
        {"rdx",2,3},{"edx",2,0},{"dx",2,2},{"dl",2,1},
        {"rbx",3,3},{"ebx",3,0},{"bx",3,2},{"bl",3,1},
        {"rsp",4,3},{"esp",4,0},{"sp",4,2},{"spl",4,1},
        {"rbp",5,3},{"ebp",5,0},{"bp",5,2},{"bpl",5,1},
        {"rsi",6,3},{"esi",6,0},{"si",6,2},{"sil",6,1},
        {"rdi",7,3},{"edi",7,0},{"di",7,2},{"dil",7,1},
        {"r8",8,3},{"r8d",8,0},{"r8w",8,2},{"r8b",8,1},
        {"r9",9,3},{"r9d",9,0},{"r9w",9,2},{"r9b",9,1},
        {"r10",10,3},{"r10d",10,0},{"r10w",10,2},{"r10b",10,1},
        {"r11",11,3},{"r11d",11,0},{"r11w",11,2},{"r11b",11,1},
        {"r12",12,3},{"r12d",12,0},{"r12w",12,2},{"r12b",12,1},
        {"r13",13,3},{"r13d",13,0},{"r13w",13,2},{"r13b",13,1},
        {"r14",14,3},{"r14d",14,0},{"r14w",14,2},{"r14b",14,1},
        {"r15",15,3},{"r15d",15,0},{"r15w",15,2},{"r15b",15,1},
    };
    for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++)
        if (cf_str_eq(name, cf_str_cstr(regs[i].name))) { *reg = regs[i].reg; *size = regs[i].size; return true; }
    return false;
}

static VValue asm_eval_slice(VParser *p, const char *ptr, int at) {
    VLexer saved = p->lex;
    VLexer lex = {.next = ptr, .token = {.kind = 0, .line = at}};
    v_advance(&lex);
    p->lex = lex;
    VValue value = expression(p, 1);
    p->lex = saved;
    return value;
}

static uint8_t asm_size_code(uint32_t bytes) { return bytes == 1 ? 1 : bytes == 2 ? 2 : bytes == 8 ? 3 : 0; }

static X86AsmArg asm_binding_arg(VAsmOperand *op) {
    X86AsmArg arg = {0};
    arg.size = asm_size_code(op->size);
    arg.reg = op->reg;
    arg.kind = op->is_memory ? X86A_MEM : X86A_REG;
    return arg;
}

static X86AsmArg asm_template_operand(VParser *p, VAsmTok *t, size_t lo, size_t hi,
                                      VAsmOperand *ops, size_t nops, int at) {
    X86AsmArg arg = {0};
    /* %[name] form */
    if (hi - lo == 4 && t[lo].tok.kind == '%' && t[lo+1].tok.kind == '[' &&
        t[lo+2].tok.kind == V_NAME && t[lo+3].tok.kind == ']') {
        for (size_t i = 0; i < nops; i++)
            if (cf_str_eq(ops[i].name, t[lo+2].tok.text)) return asm_binding_arg(&ops[i]);
        cf_die(t[lo+2].tok.line, "V: unknown asm operand '%.*s'", CF_STR_FMT(t[lo+2].tok.text));
    }
    if (hi - lo == 1 && t[lo].tok.kind == V_NAME) {
        CfStr name = t[lo].tok.text;
        for (size_t i = 0; i < nops; i++)
            if (cf_str_eq(ops[i].name, name)) return asm_binding_arg(&ops[i]);
        if (name.len == 3 && name.ptr[0] == 'c' && name.ptr[1] == 'r' && isdigit((unsigned char)name.ptr[2])) {
            arg.kind = X86A_REG; arg.cr = true; arg.crno = (uint8_t)(name.ptr[2] - '0'); arg.size = 3;
            return arg;
        }
        static const char *const segs[] = {"es", "cs", "ss", "ds", "fs", "gs"};
        for (unsigned i = 0; i < 6; i++)
            if (cf_str_eq(name, cf_str_cstr(segs[i]))) { arg.kind = X86A_REG; arg.reg = (uint8_t)(16 + i); return arg; }
        if (asm_reg_number(name, &arg.reg, &arg.size)) { arg.kind = X86A_REG; return arg; }
        cf_die(t[lo].tok.line, "V: unsupported asm operand '%.*s'", CF_STR_FMT(name));
    }
    if (hi - lo == 1 && t[lo].tok.kind == V_INTEGER) {
        arg.kind = X86A_IMM; arg.size = 0;
        arg.imm = (int32_t)signed_integer_literal(t[lo].tok, false, VT_I64);
        arg.imm64 = signed_integer_literal(t[lo].tok, false, VT_I64);
        return arg;
    }
    if (hi - lo == 2 && t[lo].tok.kind == '-' && t[lo+1].tok.kind == V_INTEGER) {
        arg.kind = X86A_IMM; arg.size = 0;
        arg.imm = (int32_t)signed_integer_literal(t[lo+1].tok, true, VT_I64);
        arg.imm64 = signed_integer_literal(t[lo+1].tok, true, VT_I64);
        return arg;
    }
    /* Memory form: [disp] ( base [, index [, scale]] ) */
    size_t i = lo;
    int32_t disp = 0;
    bool has_disp = false;
    if (t[i].tok.kind == V_INTEGER) { disp = (int32_t)signed_integer_literal(t[i].tok, false, VT_I64); has_disp = true; i++; }
    else if (t[i].tok.kind == '-' && i + 1 < hi && t[i+1].tok.kind == V_INTEGER) {
        disp = (int32_t)signed_integer_literal(t[i+1].tok, true, VT_I64); has_disp = true; i += 2;
    }
    if (i < hi && t[i].tok.kind == '(' && t[hi-1].tok.kind == ')') {
        arg.kind = X86A_MEM; arg.imm = disp; arg.has_disp = has_disp;
        size_t part = i + 1;
        for (unsigned field = 0; field < 3; field++) {
            size_t end = part;
            int depth = 0;
            while (end < hi - 1) {
                int k = t[end].tok.kind;
                if (k == '(' || k == '[') depth++;
                else if (k == ')' || k == ']') depth--;
                else if (k == ',' && !depth) break;
                end++;
            }
            if (end > part) {
                X86AsmArg sub = asm_template_operand(p, t, part, end, ops, nops, at);
                if (sub.kind != X86A_REG || sub.cr) cf_die(at, "V: unsupported asm memory operand");
                if (!field) arg.reg = sub.reg;
                else if (field == 1) { arg.idx = sub.reg; arg.has_index = true; arg.scale = 1; }
                else {
                    if (end - part != 1 || t[part].tok.kind != V_INTEGER)
                        cf_die(at, "V: unsupported asm memory scale");
                    arg.scale = (uint8_t)signed_integer_literal(t[part].tok, false, VT_I64);
                }
            }
            part = end + 1;
            if (end >= hi - 1) break;
        }
        return arg;
    }
    cf_die(at, "V: unsupported asm operand");
    return arg;
}

static void asm_statement(VParser *p, VToken at) {
    v_advance(&p->lex); /* past 'asm' */
    bool volatile_asm = kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("volatile"));
    if (volatile_asm) v_advance(&p->lex);
    VToken arch = expect(p, V_NAME, "an asm architecture");
    if (cf_str_eq(arch.text, CF_STR_LIT("raw"))) cf_die(at.line, "V: raw asm blocks are unsupported");
    if (kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("raw"))) {
        cf_die(at.line, "V: raw asm blocks are unsupported");
    }
    bool amd64 = cf_str_eq(arch.text, CF_STR_LIT("amd64")) || cf_str_eq(arch.text, CF_STR_LIT("x86_64")) ||
                 cf_str_eq(arch.text, CF_STR_LIT("x64"));
    if (!amd64 || g_cf.target_arch != ARCH_X64)
        cf_die(at.line, "V: unsupported asm architecture '%.*s'", CF_STR_FMT(arch.text));
    expect(p, '{', "'{' after asm architecture");

    /* Collect the body tokens (source slices) up to the matching brace. */
    VAsmTok *toks = NULL;
    size_t cap = 0, count = 0;
    int depth = 1;
    while (depth > 0) {
        if (!kind(p)) cf_die(at.line, "V: unterminated asm block");
        VToken tok = token(p);
        bool nl = p->lex.newline_before;
        if (tok.kind == '{') depth++;
        else if (tok.kind == '}') {
            depth--;
            v_advance(&p->lex);
            if (!depth) break;
            goto asm_push;
        }
        v_advance(&p->lex);
    asm_push:
        toks = cf_vec_reserve(toks, &cap, count + 1, sizeof(*toks));
        if (!toks) cf_die(at.line, "V: cannot allocate asm tokens");
        toks[count++] = (VAsmTok){tok, nl};
    }

    bool previous_unsafe = p->unsafe;
    p->unsafe = true;

    /* Split into sections at top-level ';': template, outputs, inputs, clobbers. */
    size_t sec_start[5] = {0}, sec_end[5] = {0};
    unsigned nsec = 1;
    {
        int d = 0;
        size_t start = 0;
        for (size_t i = 0; i < count; i++) {
            int k = toks[i].tok.kind;
            if (k == '(' || k == '[' || k == '{') d++;
            else if (k == ')' || k == ']' || k == '}') d--;
            else if (k == ';' && !d) {
                if (nsec > 4) cf_die(at.line, "V: too many asm sections");
                sec_start[nsec - 1] = start; sec_end[nsec - 1] = i;
                nsec++; start = i + 1;
            }
        }
        sec_start[nsec - 1] = start; sec_end[nsec - 1] = count;
    }

    VAsmOperand ops[16];
    size_t nops = 0;
    bool memory_clobber = false;
    for (unsigned sec = 1; sec < nsec && sec <= 3; sec++) {
        size_t i = sec_start[sec];
        while (i < sec_end[sec]) {
            if (toks[i].tok.kind == ',') { i++; continue; }
            if (sec == 3) { /* clobbers: only 'memory' matters */
                if (cf_str_eq(toks[i].tok.text, CF_STR_LIT("memory"))) memory_clobber = true;
                i++;
                continue;
            }
            if (nops >= sizeof(ops) / sizeof(ops[0])) cf_die(at.line, "V: too many asm operands");
            VAsmOperand *op = &ops[nops];
            *op = (VAsmOperand){.local = -1};
            op->output = sec == 1;
            if (toks[i].tok.kind == '+') { op->also_input = true; op->output = true; i++; }
            if (i < sec_end[sec] && toks[i].tok.kind == '=') { op->output = true; i++; }
            if (i >= sec_end[sec] || toks[i].tok.kind != V_NAME)
                cf_die(at.line, "V: expected an asm constraint");
            CfStr constraint = toks[i].tok.text;
            int constraint_line = toks[i].tok.line;
            i++;
            if (constraint.len && constraint.ptr[0] == '@') {
                /* @ccc lexes as one escaped-identifier NAME token. */
                op->is_flags = true;
                constraint = cf_str(constraint.ptr + 1, constraint.len - 1);
            }
            if (op->is_flags) { op->flags_cond = constraint; op->output = true; }
            else if (cf_str_eq(constraint, CF_STR_LIT("m"))) op->is_memory = true;
            else if (cf_str_eq(constraint, CF_STR_LIT("r")) || cf_str_eq(constraint, CF_STR_LIT("g")) ||
                     cf_str_eq(constraint, CF_STR_LIT("q")) || cf_str_eq(constraint, CF_STR_LIT("qm"))) { /* generic reg */ }
            else if (cf_str_eq(constraint, CF_STR_LIT("a"))) { op->fixed = true; op->reg = 0; }
            else if (cf_str_eq(constraint, CF_STR_LIT("b"))) { op->fixed = true; op->reg = 3; }
            else if (cf_str_eq(constraint, CF_STR_LIT("c"))) { op->fixed = true; op->reg = 1; }
            else if (cf_str_eq(constraint, CF_STR_LIT("d"))) { op->fixed = true; op->reg = 2; }
            else if (cf_str_eq(constraint, CF_STR_LIT("S")) || cf_str_eq(constraint, CF_STR_LIT("si"))) { op->fixed = true; op->reg = 6; }
            else if (cf_str_eq(constraint, CF_STR_LIT("D")) || cf_str_eq(constraint, CF_STR_LIT("di"))) { op->fixed = true; op->reg = 7; }
            else cf_die(constraint_line, "V: unsupported asm constraint '%.*s'", CF_STR_FMT(constraint));
            if (i >= sec_end[sec] || toks[i].tok.kind != '(')
                cf_die(constraint_line, "V: expected '(' after asm constraint");
            size_t expr_lo = i + 1, expr_hi = expr_lo;
            int d = 1;
            while (expr_hi < sec_end[sec]) {
                int k = toks[expr_hi].tok.kind;
                if (k == '(' || k == '[' || k == '{') d++;
                else if (k == ')' || k == ']' || k == '}') { d--; if (!d) break; }
                expr_hi++;
            }
            if (expr_hi >= sec_end[sec]) cf_die(constraint_line, "V: unterminated asm operand");
            i = expr_hi + 1;
            CfStr bind = {0};
            VToken bind_tok = {0};
            if (i < sec_end[sec] && cf_str_eq(toks[i].tok.text, CF_STR_LIT("as"))) {
                i++;
                if (i >= sec_end[sec] || toks[i].tok.kind != V_NAME) cf_die(constraint_line, "V: expected asm operand name after 'as'");
                bind = toks[i].tok.text; bind_tok = toks[i].tok; i++;
            } else if (expr_hi - expr_lo == 1 && toks[expr_lo].tok.kind == V_NAME) {
                bind = toks[expr_lo].tok.text; bind_tok = toks[expr_lo].tok;
            }
            op->name = bind;
            op->name_tok = bind_tok;
            if (op->output && !op->is_flags) {
                size_t name_at = expr_lo;
                if (name_at < expr_hi && toks[name_at].tok.kind == '*') name_at++; /* +m (*var) */
                if (expr_hi - name_at != 1 || toks[name_at].tok.kind != V_NAME)
                    cf_die(constraint_line, "V: asm output must be a local variable name");
                op->local = find_local(p, toks[name_at].tok.text);
                if (op->local < 0)
                    cf_die(constraint_line, "V: asm output '%.*s' is not a local variable", CF_STR_FMT(toks[name_at].tok.text));
                op->type = p->locals[op->local].type;
                if (op->is_memory && single_pointer_target(op->type)) op->type = single_pointer_target(op->type);
                op->name_tok = toks[name_at].tok;
                if (!bind.len) op->name = toks[name_at].tok.text;
            }
            if (op->is_flags) {
                if (expr_hi - expr_lo != 1 || toks[expr_lo].tok.kind != V_NAME)
                    cf_die(constraint_line, "V: asm flags output must be a local variable name");
                op->local = find_local(p, toks[expr_lo].tok.text);
                if (op->local < 0)
                    cf_die(constraint_line, "V: asm output '%.*s' is not a local variable", CF_STR_FMT(toks[expr_lo].tok.text));
                op->type = p->locals[op->local].type;
                op->name_tok = toks[expr_lo].tok;
                if (!bind.len) op->name = toks[expr_lo].tok.text;
            }
            /* Evaluate the operand expression for inputs (and for the
             * address of memory outputs, which must be staged). */
            if (!op->output || op->also_input || op->is_memory) {
                size_t elo = expr_lo;
                if (op->is_memory && elo < expr_hi && toks[elo].tok.kind == '*') elo++;
                if (op->is_memory && expr_hi - elo == 1 && toks[elo].tok.kind == V_NAME &&
                    find_local(p, toks[elo].tok.text) >= 0 &&
                    p->locals[find_local(p, toks[elo].tok.text)].mutable_parameter) {
                    /* mut parameter: &name yields the caller's storage pointer. */
                    char buf[192];
                    int len = snprintf(buf, sizeof(buf), "&%.*s", (int)toks[elo].tok.text.len, toks[elo].tok.text.ptr);
                    if (len < 0 || (size_t)len >= sizeof(buf)) cf_die(constraint_line, "V: asm operand name too long");
                    op->value = asm_eval_slice(p, buf, constraint_line);
                    op->size = cf_type_size(abi_type(p->locals[find_local(p, toks[elo].tok.text)].type));
                } else if (op->is_memory && expr_hi - elo == 1 && toks[elo].tok.kind == V_NAME &&
                    find_local(p, toks[elo].tok.text) >= 0 &&
                    !p->locals[find_local(p, toks[elo].tok.text)].mutable_parameter &&
                    !single_pointer_target(p->locals[find_local(p, toks[elo].tok.text)].type)) {
                    /* m (local) / +m (*local): address of the local's
                     * storage, converting plain slot locals to
                     * addressable scalar storage on first use. */
                    int li = find_local(p, toks[elo].tok.text);
                    VLocal *loc = &p->locals[li];
                    if (record_type(loc->type)) {
                        op->value = local_value(p, li);
                        op->value.type = VT_POINTER;
                    } else if (loc->scalar_offset || loc->scalar_address_slot) {
                        op->value = scalar_local_address(p, loc);
                    } else {
                        VValue cur = local_value(p, li);
                        uint32_t sz = cf_type_size(abi_type(loc->type));
                        uint32_t off = reserve_stack(p, sz, sz);
                        op->value = stack_value(p, VT_POINTER, off);
                        store_field(p, op->value, &(VField){.type = loc->type, .volatile_cell = loc->volatile_cell},
                                    coerce(p, loc->type, cur, constraint_line, false));
                        loc->scalar_offset = off + 1;
                    }
                    op->size = cf_type_size(abi_type(loc->type));
                } else {
                    if (elo >= expr_hi) cf_die(constraint_line, "V: empty asm operand expression");
                    op->value = asm_eval_slice(p, toks[elo].tok.text.ptr, constraint_line);
                    if (op->is_memory) {
                        VType pointee = single_pointer_target(op->value.type);
                        op->size = pointee ? cf_type_size(abi_type(pointee)) : 8;
                    }
                }
                if (!op->is_memory && !op->type) op->type = op->value.type;
                if (op->is_memory && !op->size) op->size = 8;
                if (op->also_input && op->output && !op->is_memory && op->local >= 0 && !op->type)
                    op->type = p->locals[op->local].type;
            }
            nops++;
        }
    }

    /* Assign physical registers. */
    {
        bool used[16] = {0};
        used[4] = used[5] = true; /* rsp, rbp */
        static const uint8_t pool[] = {0, 1, 2, 3, 6, 7, 8, 9, 10, 11};
        for (size_t i = 0; i < nops; i++) {
            VAsmOperand *op = &ops[i];
            if (op->is_flags || op->fixed) {
                if (op->fixed) { op->reg = ops[i].reg; used[op->reg] = true; }
            }
        }
        for (size_t i = 0; i < nops; i++) {
            VAsmOperand *op = &ops[i];
            if (op->fixed || op->reg) continue;
            bool assigned = false;
            for (size_t k = 0; k < sizeof(pool); k++) {
                if (used[pool[k]]) continue;
                op->reg = pool[k]; used[pool[k]] = true; assigned = true; break;
            }
            if (!assigned) cf_die(at.line, "V: inline assembly needs more registers than are available");
        }
        for (size_t i = 0; i < nops; i++)
            if (!ops[i].size) ops[i].size = cf_type_size(abi_type(ops[i].type));
    }
    bool rbx_used = false;
    for (size_t i = 0; i < nops; i++) if (ops[i].reg == 3) rbx_used = true;

    if (rbx_used) {
        uint8_t push = 0x53;
        emit(p, OP_ASM_BYTES, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE,
             (int32_t)cf_store_literal((const char *)&push, 1));
    }
    /* Park inputs in frame slots, then stage (read-write first, reversed). */
    for (size_t i = 0; i < nops; i++) {
        VAsmOperand *op = &ops[i];
        if (op->is_flags) continue;
        if (op->output && !op->also_input && !op->is_memory) continue;
        uint16_t slot = typed_slot(p, op->value.type);
        write_slot(p, slot, op->value);
        op->parked = read_slot(p, op->value.type, slot);
    }
    for (size_t k = nops; k-- > 0;) {
        VAsmOperand *op = &ops[k];
        if (!op->also_input && !op->is_memory) continue;
        emit(p, OP_X86_ASM_STAGE, 0, 0, op->parked.wire, WIRE_NONE, WIRE_NONE, (int32_t)op->reg);
    }
    for (size_t i = 0; i < nops; i++) {
        VAsmOperand *op = &ops[i];
        if (op->also_input || op->is_memory || op->output) continue;
        emit(p, OP_X86_ASM_STAGE, 0, 0, op->parked.wire, WIRE_NONE, WIRE_NONE, (int32_t)op->reg);
    }

    /* Encode template instructions (section 0), Intel operand order. */
    {
        size_t i = sec_start[0];
        while (i < sec_end[0]) {
            if (toks[i].tok.kind == V_NAME &&
                (cf_str_eq(toks[i].tok.text, CF_STR_LIT("lock")) || cf_str_eq(toks[i].tok.text, CF_STR_LIT("rep"))) &&
                i + 1 < sec_end[0] && toks[i+1].tok.kind == V_NAME && !toks[i+1].nl) {
                uint8_t prefix = cf_str_eq(toks[i].tok.text, CF_STR_LIT("lock")) ? 0xF0 : 0xF3;
                emit(p, OP_ASM_BYTES, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                     (int32_t)cf_store_literal((const char *)&prefix, 1));
                i++;
            }
            if (toks[i].tok.kind != V_NAME)
                cf_die(toks[i].tok.line, "V: unsupported asm instruction near '%.*s'", CF_STR_FMT(toks[i].tok.text));
            CfStr mnemonic = toks[i].tok.text;
            int mline = toks[i].tok.line;
            i++;
            size_t istart = i;
            int d = 0;
            while (i < sec_end[0] && (d || !toks[i].nl)) {
                int k = toks[i].tok.kind;
                if (k == '(' || k == '[' || k == '{') d++;
                else if (k == ')' || k == ']' || k == '}') d--;
                i++;
            }
            X86AsmArg args[4];
            unsigned nargs = 0;
            size_t part = istart;
            while (part < i) {
                size_t end = part;
                int dd = 0;
                while (end < i) {
                    int k = toks[end].tok.kind;
                    if (k == '(' || k == '[' || k == '{') dd++;
                    else if (k == ')' || k == ']' || k == '}') dd--;
                    else if (k == ',' && !dd) break;
                    end++;
                }
                if (nargs >= 4) cf_die(mline, "V: too many asm operands in one instruction");
                if (end > part) args[nargs++] = asm_template_operand(p, toks, part, end, ops, nops, mline);
                part = end + 1;
            }
            if (nargs >= 2) { X86AsmArg tmp = args[0]; args[0] = args[1]; args[1] = tmp; }
            X86AsmInsn insn;
            if (!cf_x64_asm_encode(mnemonic, args, nargs, &insn))
                cf_die(mline, "V: unsupported asm instruction '%.*s'", CF_STR_FMT(mnemonic));
            if (insn.len)
                emit(p, OP_ASM_BYTES, 0, insn.len, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                     (int32_t)cf_store_literal((const char *)insn.bytes, insn.len));
        }
    }

    /* Store outputs back. */
    for (size_t i = 0; i < nops; i++) {
        VAsmOperand *op = &ops[i];
        if (!op->output || op->is_memory) continue;
        if (op->is_flags) {
            char mnem[16];
            const char *suffix = op->flags_cond.len > 2 ? op->flags_cond.ptr + 2 : op->flags_cond.ptr;
            size_t sl = op->flags_cond.len > 2 ? op->flags_cond.len - 2 : op->flags_cond.len;
            if (sl > sizeof(mnem) - 4) cf_die(op->name_tok.line, "V: unsupported asm flags constraint");
            memcpy(mnem, "set", 3);
            memcpy(mnem + 3, suffix, sl);
            mnem[3 + sl] = 0;
            X86AsmArg arg = {0};
            arg.kind = X86A_REG; arg.reg = op->reg; arg.size = 1;
            X86AsmInsn insn;
            if (!cf_x64_asm_encode(cf_str_cstr(mnem), &arg, 1, &insn))
                cf_die(op->name_tok.line, "V: unsupported asm flags constraint '%.*s'", CF_STR_FMT(op->flags_cond));
            emit(p, OP_ASM_BYTES, 0, insn.len, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                 (int32_t)cf_store_literal((const char *)insn.bytes, insn.len));
        }
        uint32_t off = reserve_stack(p, op->size ? op->size : 8, storage_alignment(op->type));
        emit(p, OP_X86_ASM_STORE, 0, op->reg, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
        VValue addr = stack_value(p, op->type, off);
        VValue loaded = load_field(p, addr, &(VField){.type = op->type});
        loaded = coerce(p, op->type, loaded, op->name_tok.line, false);
        {
            VLocal *loc = &p->locals[op->local];
            if (!loc->mutable && !loc->mutable_parameter)
                cf_die(op->name_tok.line, "V: asm output '%.*s' must be mutable", CF_STR_FMT(op->name_tok.text));
            if (loc->scalar_offset) {
                VValue base = scalar_local_address(p, loc);
                store_field(p, base, &(VField){.type = op->type, .volatile_cell = loc->volatile_cell}, loaded);
            } else write_slot(p, (uint16_t)op->local, loaded);
        }
    }
    if (rbx_used) {
        uint8_t pop = 0x58;
        emit(p, OP_ASM_BYTES, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE,
             (int32_t)cf_store_literal((const char *)&pop, 1));
    }
    if (volatile_asm || memory_clobber)
        emit(p, OP_COMPILER_BARRIER, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    free(toks);
    p->unsafe = previous_unsafe;
}

static bool statement(VParser *p) {
    if (lock_start(p)) return lock_block(p, NULL);
    VToken tok = token(p);
    if (CF_DEBUG) cf_debug_location(p->program->files[p->file].path, tok.line);
    if (take(p, ';')) return false;
    if (tok.kind == V_STRUCT && peek(p) == V_NAME) {
        local_struct_declaration(p);
        return false;
    }
    if (tok.kind == '{') return block(p, NULL);
    if ((tok.kind == V_IF || tok.kind == V_MATCH) && control_is_tail(p->lex, true)) {
        return discard_expression(p);
    }
    if (take(p, V_IF)) return if_control(p, NULL);
    if (take(p, V_MATCH)) return match_control(p, NULL);
    if (take(p, V_CT_IF)) return comptime_control(p, NULL, false);
    if (take(p, V_CT_MATCH)) return comptime_match(p, NULL, false);
    if (take(p, V_CT_FOR)) return comptime_field_loop(p);
    if (take(p, V_FOR)) return emit_for(p, (CfStr){0});
    if (take(p, V_BREAK) || take(p, V_CONTINUE)) {
        loop_jump(p, tok);
        return true;
    }
    if (take(p, V_RETURN)) {
        return_statement(p, tok.line);
        return true;
    }
    if (take(p, V_DEFER)) {
        record_defer(p);
        return false;
    }
    if (take(p, V_UNSAFE)) {
        bool previous = p->unsafe;
        p->unsafe = true;
        bool terminates = block(p, NULL);
        p->unsafe = previous;
        return terminates;
    }
    if (take(p, V_GOTO)) {
        if (!p->unsafe || p->in_defer) cf_die(tok.line, "V: goto requires unsafe outside defer");
        VLabel *target = goto_label(p, expect(p, V_NAME, "a goto label"));
        jump(p, target->label);
        return true;
    }
    if (take(p, V_ASSERT)) {
        assert_statement(p, tok.line);
        return false;
    }
    if (take(p, V_SPAWN)) {
        spawn_call(p, tok.line, true);
        return false;
    }
    if (select_start(p)) return select_statement(p, false);
    if (static_local_start(p)) {
        declare_static_local(p);
        return false;
    }
    if (is_exit_call(p)) {
        exit_statement(p);
        return true;
    }
    if (tok.kind == V_NAME && cf_str_eq(tok.text, CF_STR_LIT("asm"))) {
        asm_statement(p, tok);
        return false;
    }
    if (tok.kind == V_NAME && peek(p) == ':') {
        if (p->in_defer) cf_die(tok.line, "V: labels in defer are unsupported");
        v_advance(&p->lex);
        v_advance(&p->lex);
        VLabel *entry = goto_label(p, tok);
        if (entry->defined) cf_die(tok.line, "V: duplicate label '%.*s'", CF_STR_FMT(tok.text));
        entry->defined = true;
        mark(p, entry->label);
        if (take(p, V_FOR)) return emit_for(p, tok.text);
        return false;
    }
    VLexer after_name = p->lex;
    if (tok.kind == V_NAME) v_advance(&after_name);
    if (parenthesized_index_update(p, true)) return false;
    if (assignment_start(p)) assignment(p, V_ASSIGN_STATEMENT);
    else if (tok.kind == V_FN || tok.kind == '[' ||
             (tok.kind == V_NAME && (peek(p) == '{' || peek(p) == '?' || peek(p) == '!')) ||
             tok.kind == V_ARROW || (tok.kind == '(' && v_skip_group(&after_name, '(') &&
             (after_name.token.kind == '.' || after_name.token.kind == '(')) ||
             (tok.kind == V_NAME && (peek(p) == '(' || peek(p) == '.' || peek(p) == V_ARROW ||
             type_application_followed_by(after_name, '(') ||
             (peek(p) == '[' && assignment_path(&after_name) &&
              (after_name.token.kind == '(' || after_name.token.kind == V_OR_BLOCK))))) {
        return discard_expression(p);
    }
    else cf_die(tok.line, "V: unsupported statement near '%.*s'", CF_STR_FMT(tok.text));
    return false;
}

static VType builtin_type(VToken name) {
    static const struct { CfStr name; VType type; } types[] = {
        {CF_STR_INIT("int"), VT_INT}, {CF_STR_INIT("i32"), VT_I32},
        {CF_STR_INIT("bool"), VT_BOOL}, {CF_STR_INIT("string"), VT_STRING}, {CF_STR_INIT("IError"), VT_ERROR},
        {CF_STR_INIT("array"), VT_ARRAY_VIEW}, {CF_STR_INIT("thread"), VT_THREAD},
        {CF_STR_INIT("u8"), VT_BYTE}, {CF_STR_INIT("i8"), VT_I8},
        {CF_STR_INIT("char"), CHAR_MIN < 0 ? VT_I8 : VT_BYTE}, {CF_STR_INIT("charptr"), VT_C_STRING},
        {CF_STR_INIT("i16"), VT_I16}, {CF_STR_INIT("u16"), VT_U16},
        {CF_STR_INIT("i64"), VT_I64}, {CF_STR_INIT("isize"), VT_I64},
        {CF_STR_INIT("i128"), VT_I128}, {CF_STR_INIT("u128"), VT_U128},
        {CF_STR_INIT("rune"), VT_RUNE}, {CF_STR_INIT("u32"), VT_U32},
        {CF_STR_INIT("f32"), VT_F32},
        {CF_STR_INIT("f64"), VT_F64}, {CF_STR_INIT("uint"), VT_USIZE},
        {CF_STR_INIT("usize"), VT_USIZE}, {CF_STR_INIT("u64"), VT_USIZE}, {CF_STR_INIT("voidptr"), VT_POINTER},
    };
    for (size_t i = 0; i < sizeof(types) / sizeof(*types); i++)
        if (cf_str_eq(name.text, types[i].name)) return types[i].type;
    if (cf_str_eq(name.text, CF_STR_LIT("byteptr"))) return typed_pointer_tag(VT_BYTE, 1, name.line);
    return VT_VOID;
}

static bool type_starts(int k) {
    return k == V_NAME || k == '[' || k == '(' || k == '&' || k == V_AND || k == V_FN ||
           k == V_CHAN || k == '?' || k == '$' || k == V_CT_EVAL || k == V_STRUCT || k == V_UNION;
}

static VType parse_return_type(VParser *p) {
    int at = line(p);
    if (take(p, '?')) {
        VType payload = line(p) == at && type_starts(kind(p)) ? parse_type(p) : VT_VOID;
        return option_type(payload) ? payload : option_tag(p, payload, at);
    }
    if (take(p, '!')) {
        VType payload = line(p) == at && type_starts(kind(p)) ? parse_type(p) : VT_VOID;
        return result_tag(payload, at);
    }
    return kind(p) == '{' ? VT_VOID : parse_type(p);
}

static VType parse_parameter_type(VParser *p, bool mutable, bool *variadic) {
    int at = line(p);
    *variadic = take(p, V_INCLUSIVE);
    bool bound = kind(p) == V_NAME && bound_type(p, token(p).text);
    bool anonymous = kind(p) == V_STRUCT;
    VType type = parse_type(p);
    if (anonymous && record_type(type)) {
        VRecord *record = record_of(type);
        for (unsigned i = 0; i < record->field_count; i++) record->fields[i].public = true;
    }
    if (*variadic) {
        if (mutable) cf_die(at, "V: variadic parameters cannot be mutable");
        if (kind(p) != ')' && (kind(p) != ',' || peek(p) != ')'))
            cf_die(at, "V: the variadic parameter must be last");
        return array_tag(type, 0, at);
    }
    if (mutable) check_mutable_parameter(type, bound, at);
    return type;
}

static VCallback parse_callback_signature(VParser *p, CfStr *names, bool interface_method,
                                          VParameterMask *references) {
    VCallback signature = {0};
    if (interface_method) signature.params[signature.count++] = VT_POINTER;
    expect(p, '(', "'(' in callback signature");
    if (kind(p) != ')') {
        do {
            if (signature.count == MAX_CALL_ARGS) cf_die(line(p), "V: too many callback parameters");
            bool mutable = take(p, V_MUT);
            if (names) {
                names[signature.count] = expect(p, V_NAME, "a callback parameter name").text;
            } else if (kind(p) == V_NAME && (type_starts(peek(p)) || peek(p) == V_INCLUSIVE)) {
                v_advance(&p->lex);
            }
            if (references && kind(p) == '&') set_parameter_bit(references, signature.count);
            /* A callback stores the parameter type ID without laying it out.
             * This breaks cycles such as a map of callbacks taking that map. */
            VType type = kind(p) == V_NAME && !mutable && !bound_type(p, token(p).text)
                ? find_alias(current_module(p), token(p).text) : VT_VOID;
            if (type && alias_of(type)->resolving && (peek(p) == ',' || peek(p) == ')'))
                v_advance(&p->lex);
            else
                type = parse_parameter_type(p, mutable, &signature.variadic);
            if (mutable) set_parameter_bit(&signature.mutable_params, signature.count);
            signature.params[signature.count++] = type;
        } while (more_parameters(p));
    }
    VToken close = expect(p, ')', "')' after callback parameters");
    if (line(p) == close.line && (type_starts(kind(p)) || kind(p) == '!')) {
        const VInferenceNames *outer = p->inference_names;
        VInferenceNames params = {names, signature.params, signature.count};
        if (names) p->inference_names = &params;
        signature.result = parse_return_type(p);
        p->inference_names = outer;
    }
    native_parameter_count(signature.result, signature.count, close.line);
    return signature;
}

static VType parse_pointer_target(VParser *p, unsigned depth) {
    while (kind(p) == '&' || kind(p) == V_AND) {
        depth += kind(p) == V_AND ? 2 : 1;
        v_advance(&p->lex);
    }
    if (kind(p) == V_FN || kind(p) == '[' || kind(p) == '?' || kind(p) == V_CT_EVAL ||
        (kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("typeof")) && peek(p) == '(') ||
        (kind(p) == V_NAME && builtin_type(token(p)) == VT_THREAD) ||
        (kind(p) == V_NAME && peek(p) == '[' && cf_str_eq(token(p).text, CF_STR_LIT("map")))) {
        int at = line(p);
        return typed_pointer_tag(parse_type(p), depth, at);
    }
    VToken target = expect(p, V_NAME, "a pointer target type");
    int module = -1;
    if (take(p, '.')) {
        if (cf_str_eq(target.text, CF_STR_LIT("C")))
            return pointer_tag(expect(p, V_NAME, "a C struct name"), depth, true, VT_VOID);
        module = v_find_import(&p->program->files[p->file], target.text, false);
        if (module < 0) cf_die(target.line, "V: unknown module '%.*s'", CF_STR_FMT(target.text));
        target = expect(p, V_NAME, "a qualified pointer target type");
    } else {
        if (cf_str_eq(target.text, CF_STR_LIT("char")))
            return depth == 1 ? VT_C_STRING : pointer_tag(target, depth, false, VT_VOID);
        VType builtin = builtin_type(target);
        if (builtin == VT_ARRAY_VIEW || int128_type(builtin) || vlib_scalar_receiver(builtin))
            return typed_pointer_tag(builtin, depth, target.line);
        if (builtin) return pointer_tag(target, depth, false, VT_VOID);
        VType bound = bound_type(p, target.text);
        if (bound) return typed_pointer_tag(bound, depth, target.line);
    }
    int generic = module < 0 ? unqualified_generic_record(p, target.text)
                             : find_generic_record((uint16_t)module, target.text);
    if (generic >= 0)
        return typed_pointer_tag(specialize_type(p, generic, target, false), depth, target.line);
    /* A C layout may mention a pointer to the very alias being resolved.
     * Its pointer representation does not depend on the completed layout. */
    VType alias = find_alias(module < 0 ? current_module(p) : (uint16_t)module, target.text);
    if (alias && alias_of(alias)->resolving && (module < 0 || alias_of(alias)->public)) {
        VLexer path = alias_of(alias)->target;
        if (path.token.kind == V_NAME && cf_str_eq(path.token.text, CF_STR_LIT("C"))) {
            v_advance(&path);
            if (path.token.kind == '.') {
                v_advance(&path);
                if (path.token.kind == V_NAME) return pointer_tag(path.token, depth, true, VT_VOID);
            }
        }
    }
    VType type = named_type(p, module < 0 ? current_module(p) : (uint16_t)module, target);
    if (type) return typed_pointer_tag(type, depth, target.line);
    cf_die(target.line, "V: unsupported pointer target '%.*s'", CF_STR_FMT(target.text));
}

static VType parse_pointer_type(VParser *p) {
    if (take(p, V_AND)) return parse_pointer_target(p, 2);
    expect(p, '&', "'&' in pointer type");
    return parse_pointer_target(p, 1);
}

static uint32_t fixed_array_length(VParser *p) {
    int at = line(p);
    VStaticValue length = parse_static_value(p, CF_STR_LIT("array length"));
    if (!integer_width(length.type) || length.value.integer <= 0 || length.value.integer > INT32_MAX)
        cf_die(at, "V: fixed array length must be a positive int");
    return (uint32_t)length.value.integer;
}

/* A method signature needs a type identity immediately, but the size of
 * (Self, int) or ?Self is known only after the last interface member.
 * Keep the field types and finish these layouts once Self is complete. */
static void layout_return_record(VParser *p, VRecord *record, int at) {
    for (uint32_t i = 0; i < record->field_count; i++) {
        VType item = record->fields[i].type;
        if (!record_type(item)) continue;
        VRecord *nested = record_of(item);
        if (nested->is_interface && nested->laying_out) return;
        if ((nested->is_option || nested->is_tuple) && !nested->laid_out) return;
        layout_record(p, nested);
    }
    record->alignment = record->is_option ? 8 : 1;
    for (uint32_t i = 0; i < record->field_count; i++) {
        VType item = record->fields[i].type;
        uint32_t size = record_type(item) ? record_of(item)->size :
                        item == VT_VOID ? 0 : cf_type_size(abi_type(item));
        if (record->is_option && underlying(item) == VT_STRING) {
            record->fields[i].sized_string = true;
            size = string_descriptor_size();
        }
        uint32_t align = storage_alignment(item);
        if (align > record->alignment) record->alignment = align;
        uint64_t offset = record->is_option ? record->alignment :
                          ((uint64_t)record->size + align - 1) & ~(uint64_t)(align - 1);
        if (offset + size + record->alignment - 1 > INT32_MAX) cf_die(at, "V: return type layout is too large");
        record->fields[i].offset = (uint32_t)offset;
        record->size = (uint32_t)offset + size;
        record->has_array |= borrows_array(item);
    }
    record->size = align_size(record->size, record->alignment);
    record->laid_out = true;
}

static VType tuple_tag(VParser *p, const VType *items, uint8_t count, int at) {
    if (count < 2) cf_die(at, "V: a return tuple needs at least two types");
    for (VType type = VT_RECORD_BASE; type < VT_RECORD_BASE + record_count; type++) {
        const VRecord *record = record_of(type);
        if (!record->is_tuple || record->field_count != count) continue;
        uint8_t i = 0;
        while (i < count && record->fields[i].type == items[i]) i++;
        if (i == count) return type;
    }
    VRecord *record = add_record(at);
    *record = (VRecord){.type = record->type, .alignment = 1, .module = V_MAX_MODULES,
                        .public = true, .is_tuple = true};
    size_t name_len = 0;
    for (uint8_t i = 0; i < count; i++) {
        VType item = items[i];
        add_field(record, (VField){.type = item}, at);
        int n = snprintf(record->name + name_len, sizeof(record->name) - name_len,
                         "%c%s", i ? ',' : '(', type_name(item));
        if (n < 0 || (size_t)n >= sizeof(record->name) - name_len - 1)
            cf_die(at, "V: return tuple type name is too long");
        name_len += (size_t)n;
    }
    memcpy(record->name + name_len, ")", 2);
    layout_return_record(p, record, at);
    return record->type;
}

static VType parse_tuple_type(VParser *p, int at) {
    VType items[V_MAX_TUPLE_ITEMS];
    uint8_t count = 0;
    enter(p);
    do {
        if (count == V_MAX_TUPLE_ITEMS) cf_die(at, "V: too many types in return tuple");
        items[count++] = parse_type(p);
    } while (take(p, ',') && kind(p) != ')');
    expect(p, ')', "')' after tuple types");
    p->depth--;
    return tuple_tag(p, items, count, at);
}

static VType parse_computed_type(VParser *p, VToken request);

static VType parse_type(VParser *p) {
    VToken start = token(p);
    int at = line(p);
    if (kind(p) == V_NAME && cf_str_eq(start.text, CF_STR_LIT("typeof")) &&
        (peek(p) == '(' || peek(p) == '[')) {
        v_advance(&p->lex);
        enter(p);
        VType type;
        if (kind(p) == '[') type = reflected_type_argument(p);
        else {
            v_advance(&p->lex);
            VLexer operand = p->lex;
            type = inference_expression(p, &operand, 1, 0).type;
            p->lex = operand;
            expect(p, ')', "')' after typeof operand");
        }
        p->depth--;
        if (!type) cf_die(at, "V: cannot infer the typeof operand");
        while (take(p, '.'))
            type = comptime_type_property(type, expect(p, V_NAME, "a compile-time type property"));
        if (!type) cf_die(at, "V: invalid typeof type property");
        return type;
    }
    if (p->comptime_field && kind(p) == V_NAME) {
        const VComptimeField *binding = find_comptime_binding(p, start.text);
        if (binding && binding->variant) {
            v_advance(&p->lex);
            if (kind(p) == '.') {
                VLexer member = p->lex;
                v_advance(&member);
                if (cf_str_eq(member.token.text, CF_STR_LIT("typ"))) {
                    v_advance(&member);
                    p->lex = member;
                }
            }
            return binding->field->type;
        }
    }
    if (kind(p) == V_STRUCT || kind(p) == V_UNION) return comptime_anonymous_struct(p, at);
    if (take(p, V_CT_EVAL) || (start.text.len > 1 && take(p, '$'))) return parse_computed_type(p, start);
    if (take(p, V_CHAN)) {
        enter(p);
        VType element = parse_type(p);
        p->depth--;
        return channel_tag(element, at);
    }
    if (take(p, '?')) {
        enter(p);
        VType payload = parse_type(p);
        p->depth--;
        /* A generic T or a named alias can itself resolve to ?U. */
        return option_type(payload) ? payload : option_tag(p, payload, at);
    }
    if (take(p, V_FN)) {
        enter(p);
        VCallback signature = parse_callback_signature(p, NULL, false, NULL);
        p->depth--;
        return callback_tag(signature.result, signature.params, signature.count, signature.mutable_params,
                            signature.variadic, line(p));
    }
    if (take(p, '(')) return parse_tuple_type(p, at);
    if (take(p, '[')) {
        int at = line(p);
        uint32_t length = kind(p) == ']' ? 0 : fixed_array_length(p);
        expect(p, ']', "']' in array type");
        enter(p);
        VType element = parse_type(p);
        p->depth--;
        return array_tag(element, length, at);
    }
    if (kind(p) == '&' || kind(p) == V_AND) return parse_pointer_type(p);
    VToken name = expect(p, V_NAME, "a type");
    if (cf_str_eq(name.text, CF_STR_LIT("map")) && take(p, '[')) {
        enter(p);
        VType key = parse_type(p);
        expect(p, ']', "']' in map type");
        VType value = parse_type(p);
        p->depth--;
        return map_tag(key, value, at);
    }
    VType bound = bound_type(p, name.text);
    if (bound) return bound;
    VType builtin = builtin_type(name);
    if (builtin == VT_THREAD && line(p) == name.line && (type_starts(kind(p)) || kind(p) == '!')) {
        enter(p);
        VType result = parse_return_type(p);
        p->depth--;
        return thread_tag(result, at);
    }
    if (builtin != VT_VOID) return builtin;
    VRecord *record;
    bool dotted = kind(p) == '.';
    bool foreign = dotted && cf_str_eq(name.text, CF_STR_LIT("C"));
    int imported = dotted ? v_find_import(&p->program->files[p->file], name.text, false) : -1;
    if (foreign || imported >= 0) {
        v_advance(&p->lex);
        if (foreign) {
            VToken type = expect(p, V_NAME, "a C type name");
            VType alias = c_alias_type(p, type);
            if (alias) return alias;
            VType record = declared_c_record_type(p, type);
            if (record) return record;
            /* A pointer to an opaque C object: `&C.Name` and `C.Name` are the
             * same nominal tag, so a declared global and its uses agree. */
            if (kind(p) == '&' || kind(p) == V_AND) {
                unsigned depth = 0;
                while (kind(p) == '&' || kind(p) == V_AND) {
                    depth += kind(p) == V_AND ? 2 : 1;
                    v_advance(&p->lex);
                }
                return pointer_tag(type, depth, true, VT_VOID);
            }
            if (!c_symbol(type.text)) cf_die(type.line, "V: invalid foreign type name");
            return pointer_tag(type, 1, true, VT_VOID);
        }
        name = expect(p, V_NAME, "a type name after module qualifier");
        VType alias = accessible_alias(p, (uint16_t)imported, name);
        if (alias) return alias;
        int generic = find_generic_record((uint16_t)imported, name.text);
        if (generic >= 0) return specialize_type(p, generic, name, true);
        record = accessible_record(p, (uint16_t)imported, name);
    } else {
        VType alias = unqualified_alias(p, name);
        if (alias) return alias;
        int generic = unqualified_generic_record(p, name.text);
        if (generic >= 0) return specialize_type(p, generic, name, true);
        record = unqualified_record(p, name);
    }
    if (!record && dotted && imported < 0) cf_die(name.line, "V: unknown module '%.*s'", CF_STR_FMT(name.text));
    if (!record) cf_die(name.line, "V: unsupported type '%.*s'", CF_STR_FMT(name.text));
    if (record->module == V_BUILTIN_NAMESPACE) layout_record(p, record);
    return record_tag(record);
}

static bool c_abi_scalar(VType type) {
    return type == VT_VOID || type == VT_INT || type == VT_I32 || type == VT_I64 || type == VT_BOOL ||
           type == VT_USIZE || narrow_integer(type) || unsigned_word(type) || floating(type);
}

static bool c_callback_component(VType type) {
    if (pointer_type(type) &&
        underlying(pointer_types.data[underlying(type) - VT_POINTER_BASE].target) == VT_STRING) return false;
    type = underlying(type);
    return c_abi_scalar(type) || (type != VT_NIL && c_pointer(type));
}

static bool c_abi_type(VType type) {
    if (callback_type(type)) {
        const VCallback *signature = callback_of(type);
        if (has_mutable_parameters(signature->mutable_params)) return false;
        if (!c_callback_component(signature->result)) return false;
        for (uint8_t i = 0; i < signature->count; i++)
            if (!c_callback_component(signature->params[i])) return false;
        return true;
    }
    return c_callback_component(type);
}

static bool c_symbol(CfStr name) {
    if (!name.len || name.len >= CF_IDENT_SIZE) return false;
    if (!isalpha((unsigned char)name.ptr[0]) && name.ptr[0] != '_') return false;
    for (size_t i = 1; i < name.len; i++)
        if (!isalnum((unsigned char)name.ptr[i]) && name.ptr[i] != '_') return false;
    return true;
}

static bool foreign_declaration(VLexer lex) {
    if (lex.token.kind != V_FN) return false;
    v_advance(&lex);
    if (lex.token.kind != V_NAME || !cf_str_eq(lex.token.text, CF_STR_LIT("C"))) return false;
    v_advance(&lex);
    return lex.token.kind == '.';
}

static void skip_alias_target(VParser *p);

static VType foreign_type(VParser *p, bool allow_string_result) {
    int at = line(p);
    if (p->declaring_records) {
        skip_alias_target(p);
        return VT_VOID;
    }
    VType type = parse_type(p);
    /* An empty @[typedef] C struct used by value in a C signature names a
     * typedef whose C type is pointer-sized (lwIP's udp_recv_fn is a
     * function pointer): pass it as the typedef pointer. By-value struct
     * typedefs (pthread_mutex_t fields) keep the record type elsewhere. */
    if (record_type(type)) {
        const VRecord *shape = record_of(type);
        if (shape->module == V_C_NAMESPACE && shape->opaque_c && !shape->field_count) {
            CfStr name = cf_str_cstr(shape->name + 2);
            for (size_t i = 0; i < c_records.count; i++) {
                if (!c_records.data[i].c_typedef || !cf_str_eq(c_records.data[i].name, name)) continue;
                VType pointer = pointer_tag((VToken){name, V_NAME, at}, 1, true, VT_VOID);
                pointer_types.data[pointer - VT_POINTER_BASE].c_typedef = true;
                type = pointer;
                break;
            }
        }
    }
    if (allow_string_result && underlying(type) == VT_STRING) return type;
    if (type == VT_VOID || !c_abi_type(type))
        cf_die(at, "V: unsupported C ABI type '%s' (raw %u)", type_name(type), type);
    return type;
}

static void save_foreign(VParser *p, VForeign signature, const VType *params) {
    VToken symbol = {signature.name, V_NAME, signature.line};
    VForeign *previous = find_foreign(signature.name);
    if (previous) {
        if (previous->constant != signature.constant)
            cf_die(symbol.line, "V: '%.*s' declared as both a C constant and a function", CF_STR_FMT(symbol.text));
        const VType *previous_params = signature.count && previous->count
            ? foreign_params.data + previous->param_offset : NULL;
        bool matches = previous->count == signature.count && previous->variadic == signature.variadic &&
                       same_abi_type(foreign_abi_type(previous->result, symbol.line),
                                     foreign_abi_type(signature.result, symbol.line));
        for (uint8_t i = 0; matches && i < signature.count; i++)
            matches = same_abi_type(foreign_abi_type(previous_params[i], symbol.line),
                                    foreign_abi_type(params[i], symbol.line));
        if (!matches) cf_die(symbol.line, "V: conflicting C ABI signatures for '%.*s'", CF_STR_FMT(symbol.text));
        if (!same_parameter_mask(previous->mutable_params, signature.mutable_params) ||
            previous->result != signature.result ||
            (signature.count && memcmp(previous_params, params, signature.count * sizeof(*params))))
            cf_die(symbol.line, "V: conflicting C declaration for '%.*s'", CF_STR_FMT(symbol.text));
        previous->noreturn |= signature.noreturn;
        signature.noreturn = previous->noreturn;
        if (previous->c_extern) return;
        signature.param_offset = previous->param_offset;
    }
    if ((p->bridge_context || signature.constant) && !signature.variadic && !signature.c_extern) {
        if (previous && previous->header_file) return;
        const VFile *file = &p->program->files[p->file];
        char canonical[PATH_MAX];
        const char *path = file->path ? file->path : p->program->root;
        if (realpath(path, canonical)) path = canonical;
        char bridge[CF_IDENT_SIZE];
        snprintf(bridge, sizeof(bridge), "__cf_v_h_%08x_%08x",
                 cf_str_hash(cf_str_cstr(path)), cf_str_hash(signature.name));
        signature.id = declare_external(p, cf_str_cstr(bridge), signature.address ? VT_POINTER : signature.result, params,
                                        signature.count, false);
        signature.header_file = p->file + 1;
    } else {
        if (previous && !signature.c_extern) return;
        signature.id = declare_external(p, signature.c_name.len ? signature.c_name : signature.name,
                                        signature.result, params, signature.count, signature.variadic);
    }
    if (previous) *previous = signature;
    else {
        if (foreign_count == MAX_EXTERNS) cf_die(symbol.line, "V: too many C declarations");
        signature.param_offset = (uint32_t)foreign_params.count;
        if (signature.count) {
            size_t end = foreign_params.count + signature.count;
            VType *data = V_RESERVE(foreign_params, end, symbol.line, "V: cannot allocate C function parameters");
            memcpy(data + foreign_params.count, params, signature.count * sizeof(*params));
            foreign_params.count = end;
        }
        foreign_functions[foreign_count++] = signature;
    }
}

static void register_foreign(VParser *p, bool c_extern, bool noreturn, CfStr c_name) {
    expect(p, V_FN, "'fn'");
    expect(p, V_NAME, "'C'");
    expect(p, '.', "'.' in C declaration");
    VToken symbol = expect(p, V_NAME, "a C function name");
    if (!c_symbol(symbol.text)) cf_die(symbol.line, "V: invalid C function name");
    VForeign signature = {.name = symbol.text, .c_name = c_name, .line = symbol.line,
                          .c_extern = c_extern, .noreturn = noreturn};
    VType params[MAX_CALL_ARGS];
    expect(p, '(', "'(' in C declaration");
    if (kind(p) != ')') {
        do {
            if (kind(p) == V_NAME && peek(p) == V_INCLUSIVE) v_advance(&p->lex);
            if (take(p, V_INCLUSIVE)) {
                signature.variadic = true;
                if (kind(p) != ')') foreign_type(p, false);
                break;
            }
            if (signature.count == MAX_CALL_ARGS) cf_die(line(p), "V: too many C parameters");
            bool mutable = take(p, V_MUT);
            if (kind(p) == V_NAME && type_starts(peek(p)))
                v_advance(&p->lex);
            VType param;
            if (mutable && !p->declaring_records) {
                /* A mut record parameter passes by pointer, so wrap before
                 * the ABI check (Vinix: fn C.event__trigger(mut event
                 * eventstruct.Event, ...) u64. */
                param = parse_type(p);
                set_parameter_bit(&signature.mutable_params, signature.count);
                param = typed_pointer_tag(param, 1, symbol.line);
                if (!c_abi_type(param)) cf_die(line(p), "V: unsupported C ABI type");
            } else param = foreign_type(p, false);
            params[signature.count++] = param;
        } while (more_parameters(p));
    }
    VToken close = expect(p, ')', "')' after C parameters");
    if (line(p) == close.line && type_starts(kind(p)))
        signature.result = foreign_type(p, true);
    if (!p->declaring_records) save_foreign(p, signature, params);
}

static void register_foreign_constant(VParser *p) {
    VToken symbol = expect(p, V_NAME, "a C constant name");
    if (!c_symbol(symbol.text)) cf_die(symbol.line, "V: invalid C constant name");
    VType type = foreign_type(p, false);
    take(p, ';');
    if (p->declaring_records) return;
    if (callback_type(type)) cf_die(symbol.line, "V: C constants cannot have a callback type");
    if (type == VT_INT && cf_str_eq(symbol.text, CF_STR_LIT("errno"))) {
        register_libc_variable(p, symbol);
        return;
    }
    save_foreign(p, (VForeign){.name = symbol.text, .line = symbol.line, .result = type, .constant = true}, NULL);
}

static const VForeign *register_libc_variable(VParser *p, VToken name) {
    const char *header;
    VType type;
    bool address = cf_str_eq(name.text, CF_STR_LIT("errno"));
    if (address) {
        header = "errno.h";
        type = VT_INT;
    } else if (cf_str_eq(name.text, CF_STR_LIT("stdin")) || cf_str_eq(name.text, CF_STR_LIT("stdout")) ||
               cf_str_eq(name.text, CF_STR_LIT("stderr"))) {
        header = "stdio.h";
        type = pointer_tag((VToken){CF_STR_LIT("FILE"), V_NAME, name.line}, 1, true, VT_VOID);
    } else if (cf_str_eq(name.text, CF_STR_LIT("environ")) && strcmp(v_target_platform(), "windows")) {
        header = NULL;
        type = pointer_tag((VToken){CF_STR_LIT("char"), V_NAME, name.line}, 2, false, VT_VOID);
    } else {
        return NULL;
    }
    if (header) v_add_bridge_header(p->file, header, true, name.line);
    save_foreign(p, (VForeign){.name = name.text, .line = name.line, .result = type,
                               .constant = true, .address = address}, NULL);
    return find_foreign(name.text);
}

static void check_header_bridge(const VProgram *program, uint16_t file, int at) {
    if ((!cli_input && !(g_cf.cli_flags & CLI_HOSTED)) || g_cf.target_arch != HOST_ARCH ||
        strcmp(v_target_platform(), v_host_platform()) != 0) {
        g_cf.diagnostic_file = program->files[file].path;
        cf_die(at, "V: C header bridges require hosted output for this host");
    }
}

static bool referenced_foreign_calls[MAX_EXTERNS];

static void mark_referenced_foreign_calls(void) {
    for (uint32_t i = 0; i < g_cf.node_count; i++) {
        const Node *node = &g_cf.nodes[i];
        if (node->op == OP_EXTERN_CALL || (node->op == OP_CORE_ADDR && node->aux))
            referenced_foreign_calls[node->imm] = true;
    }
}

static void collect_header_call(const VProgram *program, const VForeign *function, uint16_t external,
                                const uint16_t *callbacks) {
    uint16_t file = function->header_file - 1;
    check_header_bridge(program, file, function->line);
    VBridgeArgument arguments[MAX_CALL_ARGS] = {0};
    for (uint8_t i = 0; i < function->count; i++) {
        if (callbacks && callbacks[i]) {
            arguments[i].name = foreign_by_id(callbacks[i] - 1)->name;
            continue;
        }
        /* Macros such as FD_SET dereference their arguments directly.
         * Restore the declared C typedef at the call site after ABI lowering. */
        VType param = underlying(foreign_params.data[function->param_offset + i]);
        if (!pointer_type(param)) continue;
        const VPointerType *pointer = &pointer_types.data[param - VT_POINTER_BASE];
        if (pointer->depth == 1 && pointer->c_typedef)
            arguments[i] = (VBridgeArgument){cf_str_cstr(pointer->name + 3), true}; /* &C. */
    }
    v_use_header_bridge(file, external, function->name, function->constant, function->address,
                        arguments, function->line);
}

static void collect_c_header_bridges(const VProgram *program) {
    mark_referenced_foreign_calls();
    for (unsigned i = 0; i < foreign_count; i++) {
        const VForeign *function = &foreign_functions[i];
        if (!function->header_file || !referenced_foreign_calls[function->id]) continue;
        collect_header_call(program, function, function->id, NULL);
    }
    for (size_t i = 0; i < bound_header_calls.count; i++) {
        const VBoundHeaderCall *binding = &bound_header_calls.data[i];
        if (!referenced_foreign_calls[binding->external]) continue;
        const VForeign *function = foreign_by_id(binding->original);
        collect_header_call(program, function, binding->external, binding->callbacks);
    }
    for (size_t i = 0; i < globals.count; i++) {
        const VGlobal *global = &globals.data[i];
        if (!global->c_initializer.kind || !referenced_foreign_calls[global->c_address]) continue;
        check_header_bridge(program, global->file, global->line);
        bool c_typedef = pointer_types.data[global->type - VT_POINTER_BASE].c_typedef ||
            find_alias(V_C_NAMESPACE, global->c_type.text);
        v_use_c_global(global->file, global->c_address, global->c_type.text, global->c_initializer.text,
                       c_typedef, global->line);
    }
}

static VStaticValue comptime_interpolated_string(VParser *p, VToken text);

#include "constants.inc"

static VNamedType *register_named_type(VParser *p, VToken name, bool public, uint16_t module) {
    if (name.text.len >= CF_IDENT_SIZE) cf_die(name.line, "V: type name is too long");
    if (find_alias(module, name.text) || (module != V_C_NAMESPACE &&
        (builtin_type(name) || find_record(module, name.text) || find_generic_record(module, name.text) >= 0)))
        cf_die(name.line, "V: duplicate type '%.*s'", CF_STR_FMT(name.text));
    VNamedType *type = allocate_named_type(name.line);
    *type = (VNamedType){.module = module, .file = p->file, .public = public};
    cf_str_terminate(type->name, name.text);
    return type;
}

static VRecord *register_concrete_record(VParser *p, VToken name, VLexer body, bool public) {
    if (name.text.len >= CF_IDENT_SIZE) cf_die(name.line, "V: record name is too long");
    VRecord *record = add_record(name.line);
    *record = (VRecord){.type = record->type, .module = current_module(p), .file = p->file, .public = public,
                        .alignment = 1, .body = body};
    cf_str_terminate(record->name, name.text);
    return record;
}

static VTypeParams type_parameter_names(VParser *p);

static VGenericRecord *register_generic_record(VParser *p, VToken name, VTypeParams params,
                                               VLexer body, bool public) {
    if (name.text.len >= CF_IDENT_SIZE) cf_die(name.line, "V: generic type name is too long");
    if (generic_records.count == UINT16_MAX) cf_die(name.line, "V: too many generic types");
    VGenericRecord *data = V_RESERVE(generic_records, generic_records.count + 1, name.line,
                                     "V: cannot allocate generic types");
    VGenericRecord *generic = &data[generic_records.count++];
    *generic = (VGenericRecord){.name = name.text, .type_params = params, .body = body,
        .module = current_module(p), .file = p->file, .alignment = 1, .public = public};
    return generic;
}

static void register_interface(VParser *p, bool public, bool heap) {
    VToken name = expect(p, V_NAME, "an interface name");
    VTypeParams params = {0};
    if (take(p, '[')) params = type_parameter_names(p);
    VLexer body = p->lex;
    if (kind(p) != '{') cf_die(line(p), "V: expected '{' after interface name");
    skip_block(&p->lex);
    if (!p->declaring_records) return;
    uint16_t module = current_module(p);
    if (builtin_type(name) || find_alias(module, name.text) || find_record(module, name.text) ||
        find_generic_record(module, name.text) >= 0)
        cf_die(name.line, "V: duplicate type '%.*s'", CF_STR_FMT(name.text));
    if (params.count) {
        VGenericRecord *generic = register_generic_record(p, name, params, body, public);
        generic->is_interface = true;
        generic->heap = heap;
    } else {
        VRecord *record = register_concrete_record(p, name, body, public);
        record->is_interface = true;
        record->heap = heap;
    }
}

static void skip_alias_target(VParser *p) {
    if (take(p, V_STRUCT) || take(p, V_UNION)) {
        skip_block(&p->lex);
        return;
    }
    while (take(p, '[')) {
        unsigned depth = 1;
        do {
            int k = kind(p);
            if (!k) cf_die(line(p), "V: expected ']' in array type");
            if (k == '[') depth++;
            if (k == ']') depth--;
            v_advance(&p->lex);
        } while (depth);
    }
    if (take(p, '?') || take(p, V_CHAN)) {
        enter(p);
        skip_alias_target(p);
        p->depth--;
        return;
    }
    if (take(p, '(')) {
        enter(p);
        do { skip_alias_target(p); } while (take(p, ',') && kind(p) != ')');
        expect(p, ')', "')' after tuple types");
        p->depth--;
        return;
    }
    if (take(p, '&') || take(p, V_AND)) {
        enter(p);
        skip_alias_target(p);
        p->depth--;
        return;
    }
    if (kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("thread"))) {
        int at = line(p);
        v_advance(&p->lex);
        if (at == line(p) && (take(p, '!') || type_starts(kind(p)))) {
            enter(p);
            skip_alias_target(p);
            p->depth--;
        }
        return;
    }
    if (kind(p) == V_CT_EVAL || (kind(p) == '$' && token(p).text.len > 1)) {
        int at = line(p);
        v_advance(&p->lex);
        if (kind(p) == '[' && !v_skip_group(&p->lex, '[')) cf_die(at, "V: invalid type arguments");
        if (!v_skip_group(&p->lex, '(')) cf_die(at, "V: expected a $comptime(...) type");
        return;
    }
    if (take(p, V_FN)) {
        enter(p);
        expect(p, '(', "'(' in callback type");
        unsigned depth = 1;
        while (kind(p) && depth) {
            int k = kind(p);
            int at = line(p);
            v_advance(&p->lex);
            if (k == '(') depth++;
            if (k == ')') {
                depth--;
                if (!depth && at == line(p)) {
                    if (kind(p) == '!' || kind(p) == '?') v_advance(&p->lex);
                    if (at == line(p) && type_starts(kind(p))) skip_alias_target(p);
                }
            }
        }
        if (depth) cf_die(line(p), "V: unterminated callback type");
        p->depth--;
    } else {
        VToken name = expect(p, V_NAME, "an alias target type");
        if (cf_str_eq(name.text, CF_STR_LIT("map")) && take(p, '[')) {
            enter(p);
            skip_alias_target(p);
            expect(p, ']', "']' in map type");
            skip_alias_target(p);
            p->depth--;
            return;
        }
        if (take(p, '.')) expect(p, V_NAME, "a qualified target type");
        if (take(p, '[')) {
            enter(p);
            do { skip_alias_target(p); } while (take(p, ',') && kind(p) != ']');
            expect(p, ']', "']' after generic type arguments");
            p->depth--;
        }
    }
}

static uint32_t v_type_size(VParser *p, VType type, int at) {
    VType base = underlying(type);
    if (base == VT_STRING) return string_descriptor_size();
    /* The public V interface descriptor is a data and dispatch pointer.
     * CFabric keeps additional dispatch slots in its internal storage. */
    if (interface_type(base)) return 2 * cf_type_size(abi_type(VT_POINTER));
    if (base == VT_ARRAY_VIEW || (array_type(base) && !array_of(base).length))
        return V_ARRAY_DESCRIPTOR_SIZE;
    if (record_type(base)) {
        VRecord *record = record_of(base);
        layout_record(p, record);
        return record->size;
    }
    if (array_type(base) && array_of(base).length) {
        VArrayType array = array_of(base);
        enter(p);
        uint64_t size = (uint64_t)array.length * v_type_size(p, array.element, at);
        p->depth--;
        if (size > UINT32_MAX) cf_die(at, "V: sizeof exceeds u32");
        return (uint32_t)size;
    }
    if (base != VT_VOID && (callback_type(base) || channel_type(base) || c_abi_scalar(base) || c_pointer(base)))
        return cf_type_size(abi_type(base));
    cf_die(at, "V: sizeof is unsupported for '%s'", type_name(type));
}

static VStaticValue parse_sizeof(VParser *p, int at) {
    if (p->scanning_static) {
        skip_constant_args(p);
        return (VStaticValue){0};
    }
    if (kind(p) == V_CSTRING && peek(p) == ')') {
        uint32_t previous = g_cf.str_used;
        VToken string = token(p);
        string.text = cf_str(string.text.ptr + 1, string.text.len - 1);
        uint32_t offset = v_store_string(string);
        uint32_t size = g_cf.str_used - offset;
        g_cf.str_used = previous;
        v_advance(&p->lex);
        expect(p, ')', "')' after sizeof operand");
        return (VStaticValue){.type = VT_U32, .value.integer = size};
    }
    bool wrapped = kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("typeof")) && peek(p) == '(';
    if (wrapped) {
        v_advance(&p->lex);
        v_advance(&p->lex);
    }
    VType type = type_or_expression(p);
    if (wrapped) expect(p, ')', "')' after typeof operand");
    expect(p, ')', "')' after sizeof operand");
    return (VStaticValue){.type = VT_U32, .value.integer = v_type_size(p, type, at)};
}

static VStaticValue parse_offsetof(VParser *p, int at) {
    VType type = VT_VOID;
    if (p->scanning_static) skip_alias_target(p);
    else type = parse_type(p);
    expect(p, ',', "',' after __offsetof type");
    VToken member = expect(p, V_NAME, "a field name in __offsetof");
    expect(p, ')', "')' after __offsetof field");
    if (p->scanning_static) return (VStaticValue){0};
    if (!record_type(type) || interface_type(type)) cf_die(at, "V: __offsetof requires a struct or union");
    VRecord *record = record_of(type);
    layout_record(p, record);
    VField field;
    const VRecord *owner = select_field(record, member, &field);
    if (!owner) cf_die(at, "V: unknown field '%.*s' of '%s'", CF_STR_FMT(member.text), record->name);
    check_field_access(p, owner, &field, at);
    return (VStaticValue){.type = VT_U32, .value.integer = field.offset};
}

static void register_alias(VParser *p, bool public) {
    VToken name = expect(p, V_NAME, "a type name");
    bool foreign = cf_str_eq(name.text, CF_STR_LIT("C")) && take(p, '.');
    if (foreign) name = expect(p, V_NAME, "a C type name");
    VTypeParams params = {0};
    if (!foreign && take(p, '[')) params = type_parameter_names(p);
    expect(p, '=', "'=' in type declaration");
    VLexer target = p->lex;
    skip_alias_target(p);
    if (foreign) {
        if (kind(p) == '|') cf_die(name.line, "V: C type aliases require a scalar or pointer");
        if (p->declaring_records) {
            if (!find_alias(V_C_NAMESPACE, name.text))
                register_named_type(p, name, public, V_C_NAMESPACE)->target = target;
        } else {
            VLexer after = p->lex;
            p->lex = target;
            VType type = underlying(parse_type(p));
            if (type != c_alias_type(p, name))
                cf_die(name.line, "V: conflicting declarations of C type '%.*s'", CF_STR_FMT(name.text));
            p->lex = after;
        }
        return;
    }
    bool sum = kind(p) == '|';
    bool direct_variant = params.count == 1 && cf_str_eq(params.names[0], target.token.text);
    while (take(p, '|')) {
        if (params.count == 1 && cf_str_eq(params.names[0], token(p).text)) direct_variant = true;
        skip_alias_target(p);
    }
    if (!p->declaring_records) return;
    uint16_t module = current_module(p);
    if (!sum && !params.count) {
        register_named_type(p, name, public, module)->target = target;
        return;
    }
    if (builtin_type(name) || find_alias(module, name.text) || find_record(module, name.text) ||
        find_generic_record(module, name.text) >= 0)
        cf_die(name.line, "V: duplicate type '%.*s'", CF_STR_FMT(name.text));
    if (params.count) {
        VGenericRecord *generic = register_generic_record(p, name, params, target, public);
        generic->is_sum = sum;
        generic->direct_variant = sum && direct_variant;
        generic->is_alias = !sum;
    } else {
        register_concrete_record(p, name, target, public)->is_sum = true;
    }
}

static VStaticValue enum_initializer(VParser *p, CfStr name) {
    VLexer after = p->lex;
    bool negative = after.token.kind == '-';
    if (negative || after.token.kind == '+') v_advance(&after);
    if (after.token.kind == V_INTEGER) {
        VToken number = after.token;
        v_advance(&after);
        if (!arith_op(after.token.kind)) {
            VType literal_type = negative ? VT_I64 : VT_USIZE;
            p->lex = after;
            return (VStaticValue){.type = literal_type,
                                  .value.integer = signed_integer_literal(number, negative, literal_type)};
        }
    }
    return parse_static_value(p, name);
}

static void add_enum_member(VEnumMember member, int at) {
    VEnumMember *data = V_RESERVE(enum_members, enum_members.count + 1, at, "V: cannot allocate enum members");
    data[enum_members.count++] = member;
}

static void register_builtin_enums(VParser *p) {
    static const VEnumMember states[] = {
        {.name = CF_STR_INIT("success"), .value = V_CHANNEL_SUCCESS},
        {.name = CF_STR_INIT("not_ready"), .value = V_CHANNEL_NOT_READY},
        {.name = CF_STR_INIT("closed"), .value = V_CHANNEL_CLOSED},
    };
    VToken name = {.text = CF_STR_LIT("ChanState"), .kind = V_NAME};
    VNamedType *type = register_named_type(p, name, true, V_BUILTIN_NAMESPACE);
    channel_state_type = VT_ALIAS_BASE + named_types.count - 1;
    type->base = VT_I32;
    type->enum_first = enum_members.count;
    type->enum_count = sizeof(states) / sizeof(*states);
    type->enum_values = type->enum_count;
    for (size_t i = 0; i < type->enum_count; i++) add_enum_member(states[i], 0);

    static const VEnumMember flags[] = {
        {.name = CF_STR_INIT("noslices"), .value = V_ARRAY_NOSLICES},
        {.name = CF_STR_INIT("noshrink"), .value = 1u << 1},
        {.name = CF_STR_INIT("nogrow"), .value = V_ARRAY_NOGROW},
        {.name = CF_STR_INIT("nofree"), .value = V_ARRAY_NOFREE},
        {.name = CF_STR_INIT("managed"), .value = V_ARRAY_MANAGED},
        {.name = CF_STR_INIT("noscan_data"), .value = V_ARRAY_NOSCAN_DATA},
        {.name = CF_STR_INIT("is_slice"), .value = V_ARRAY_IS_SLICE},
    };
    name.text = CF_STR_LIT("ArrayFlags");
    type = register_named_type(p, name, true, V_BUILTIN_NAMESPACE);
    type->flag_enum = true;
    array_flags_type = VT_ALIAS_BASE + named_types.count - 1;
    type->base = VT_U32;
    type->enum_first = enum_members.count;
    type->enum_count = sizeof(flags) / sizeof(*flags);
    type->enum_values = type->enum_count;
    for (size_t i = 0; i < type->enum_count; i++) add_enum_member(flags[i], 0);
}

static VMemberAttributes parse_member_attributes(VParser *p, bool *required);

/* Resolve individual members so a forward reference can reenter an
 * enum through an independent member without forming a cycle. */
static void resolve_enum_member(VParser *p, VType owner, size_t index) {
    VEnumMember *member = &enum_members.data[index];
    if (!member->pending) return;
    if (member->resolving) cf_die(member->line, "V: circular enum value '%.*s'", CF_STR_FMT(member->name));
    member->resolving = true;
    enter(p);
    const VNamedType *type = alias_of(owner);
    VType base = type->base;
    bool flag = type->flag_enum;
    unsigned width = integer_width(base);
    bool uns = unsigned_integer(base);
    uint64_t max = (uns ? UINT64_MAX : INT64_MAX) >> (64 - width);
    int64_t min = uns ? 0 : -(int64_t)max - 1;
    uint64_t next = 0;
    bool overflow = false;
    if (member->initializer.token.kind) {
        VLexer saved = p->lex;
        uint16_t file = p->file;
        VType expected = p->expected_enum, integer = p->expected_integer;
        VType initializing = p->initializing_enum;
        VComptimeFrame *frame = p->comptime_frame;
        const char *path = g_cf.diagnostic_file;
        p->lex = member->initializer;
        p->file = type->file;
        p->expected_enum = p->initializing_enum = owner;
        p->expected_integer = VT_VOID;
        p->comptime_frame = NULL;
        g_cf.diagnostic_file = p->program->files[p->file].path;
        VStaticValue initial = enum_initializer(p, member->name);
        member = &enum_members.data[index];
        if (!integer_width(initial.type)) cf_die(member->line, "V: an enum value must be an integer");
        next = (uint64_t)initial.value.integer;
        bool nonnegative = unsigned_integer(initial.type) || initial.value.integer >= 0;
        overflow = nonnegative ? next > max : initial.value.integer < min;
        p->lex = saved;
        p->file = file;
        p->expected_enum = expected;
        p->expected_integer = integer;
        p->initializing_enum = initializing;
        p->comptime_frame = frame;
        g_cf.diagnostic_file = path;
    } else if (index != type->enum_first) {
        resolve_enum_member(p, owner, index - 1);
        uint64_t previous = (uint64_t)enum_members.data[index - 1].value;
        if (flag) previous = (unsigned)__builtin_ctzll(previous);
        overflow = previous == max;
        next = previous + 1;
    }
    member = &enum_members.data[index];
    if (overflow || (flag && next >= width))
        cf_die(member->line, "V: enum value overflows %s", type_name(base));
    member->value = integer_bits(base, flag ? UINT64_C(1) << next : next).value.integer;
    member->pending = member->resolving = false;
    p->depth--;
}

static void resolve_enum(VParser *p, VType owner) {
    const VNamedType *type = alias_of(owner);
    size_t first = type->enum_first, count = type->enum_count;
    if (!count || type->enum_values) return;
    for (size_t i = first; i < first + count; i++) {
        resolve_enum_member(p, owner, i);
        VEnumMember *member = &enum_members.data[i];
        bool duplicate = false;
        for (size_t j = first; j < i; j++)
            if (member->value == enum_members.data[j].value) duplicate = true;
        VNamedType *resolved = &named_types.data[owner - VT_ALIAS_BASE];
        if (duplicate && !resolved->allow_multiple) cf_die(member->line, "V: duplicate enum value");
        resolved->enum_values += !duplicate;
    }
}

static void register_enum(VParser *p, bool public, bool flag, bool allow_multiple, VLexer attributes) {
    VToken name = expect(p, V_NAME, "an enum name");
    VType base = flag ? VT_U32 : VT_I32;
    if (take(p, V_AS)) {
        VToken backing = expect(p, V_NAME, "an enum backing type");
        base = builtin_type(backing);
        if (!integer_width(base)) cf_die(backing.line, "V: an enum backing type must be an integer type");
    }
    if (kind(p) != '{') cf_die(line(p), "V: expected '{' after enum name");
    if (!p->declaring_records) {
        skip_block(&p->lex);
        return;
    }
    VNamedType *type = register_named_type(p, name, public, current_module(p));
    VLexer body = p->lex;
    p->lex = attributes;
    type->attributes = parse_member_attributes(p, NULL);
    p->lex = body;
    type->base = base;
    type->flag_enum = flag;
    type->enum_first = enum_members.count;
    v_advance(&p->lex);
    type->allow_multiple = allow_multiple;
    VType owner = (VType)(VT_ALIAS_BASE + (type - named_types.data));
    size_t first = type->enum_first;
    while (!take(p, '}')) {
        VToken member = expect_member_name(p, "an enum member");
        VEnumMember entry = {.name = member.text, .line = member.line, .pending = true};
        if (take(p, '=')) {
            entry.initializer = p->lex;
            bool scanning = p->scanning_static;
            p->scanning_static = true;
            enum_initializer(p, member.text);
            p->scanning_static = scanning;
        }
        for (size_t i = first; i < enum_members.count; i++)
            if (cf_str_eq(member.text, enum_members.data[i].name))
                cf_die(member.line, "V: duplicate enum member '%.*s'", CF_STR_FMT(member.text));
        entry.attributes = parse_member_attributes(p, NULL);
        add_enum_member(entry, member.line);
        take(p, ',');
    }
    if (first == enum_members.count) cf_die(name.line, "V: an enum needs at least one member");
    named_types.data[owner - VT_ALIAS_BASE].enum_count = enum_members.count - first;
    if (current_module(p) == V_BUILTIN_NAMESPACE) resolve_enum(p, owner);
}

static void resolve_alias_type(VParser *p, VType type) {
    VNamedType *alias = &named_types.data[type - VT_ALIAS_BASE];
    if (alias->base) return;
    if (alias->resolving) cf_die(line(p), "V: circular type alias '%s'", alias->name);
    alias->resolving = true;
    enter(p);
    VLexer after = p->lex;
    uint16_t file = p->file, bindings = p->bindings;
    VComptimeFrame *frame = p->comptime_frame;
    const char *path = g_cf.diagnostic_file;
    p->lex = alias->target;
    p->file = alias->file;
    p->bindings = alias->bindings;
    p->comptime_frame = NULL;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    VType aliased = parse_type(p);
    VType base = underlying(aliased);
    /* A nested generic alias can grow the named type table. */
    alias = &named_types.data[type - VT_ALIAS_BASE];
    if (alias->module == V_C_NAMESPACE && !(c_abi_scalar(base) || c_pointer(base)))
        cf_die(alias->target.token.line, "V: C type aliases require a scalar or pointer");
    alias->aliased = aliased;
    alias->base = base;
    alias->enum_base = enum_identity(aliased);
    alias->resolving = false;
    g_cf.diagnostic_file = path;
    p->lex = after;
    p->file = file;
    p->bindings = bindings;
    p->comptime_frame = frame;
    p->depth--;
}

static VTypeParams type_parameter_names(VParser *p) {
    VTypeParams params = {0};
    do {
        VToken name = expect(p, V_NAME, "a generic type parameter");
        if (params.count == V_MAX_TYPE_PARAMS) cf_die(name.line, "V: too many generic type parameters");
        for (uint8_t i = 0; i < params.count; i++)
            if (cf_str_eq(name.text, params.names[i]))
                cf_die(name.line, "V: duplicate generic type parameter '%.*s'", CF_STR_FMT(name.text));
        if (kind(p) == V_NAME) {
            params.constraints[params.count] = p->lex;
            skip_alias_target(p);
        }
        params.names[params.count++] = name.text;
    } while (take(p, ',') && kind(p) != ']');
    expect(p, ']', "']' after generic type parameters");
    return params;
}

typedef struct {
    uint32_t alignment, size;
    uint8_t pack;
    bool custom_pack;
} VLayoutAttributes;

static bool implements_clause(VLexer lex) {
    return lex.token.kind == V_NAME && cf_str_eq(lex.token.text, CF_STR_LIT("implements"));
}

static void skip_implements(VParser *p) {
    if (!implements_clause(p->lex)) return;
    v_advance(&p->lex);
    do { skip_alias_target(p); } while (take(p, ','));
}

/* A struct can precede both its interfaces and the methods that satisfy them.
 * Revisit its declaration once the methods and concrete field types are known. */
static void check_implements(VParser *p, const VRecord *record) {
    if (!implements_clause(record->body)) return;
    VLexer after = p->lex;
    uint16_t file = p->file, bindings = p->bindings;
    const char *path = g_cf.diagnostic_file;
    p->file = record->file;
    p->bindings = record->bindings;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    p->lex = record->body;
    v_advance(&p->lex);
    do {
        int at = line(p);
        VType required = parse_type(p);
        if (!interface_type(required)) cf_die(at, "V: implements requires an interface type");
        if (!comptime_implements(p, record->type, required))
            cf_die(at, "V: '%s' does not implement '%s'", record->name, type_name(required));
    } while (take(p, ','));
    p->file = file;
    p->bindings = bindings;
    p->lex = after;
    g_cf.diagnostic_file = path;
}

/* An offset on the last field selects the explicit layout rules for the
 * whole declaration. Notice it when collecting the body, even for an
 * unused generic or C declaration that will never be laid out. */
static bool skip_record_body(VParser *p) {
    expect(p, '{', "'{' after struct name");
    bool offsets = false;
    while (!take(p, '}')) {
        if (!kind(p)) cf_die(line(p), "V: unterminated struct");
        if (kind(p) == '{') {
            skip_block(&p->lex);
        } else if (take(p, '@')) {
            expect(p, '[', "'[' in field attribute");
            while (!take(p, ']')) {
                if (!kind(p)) cf_die(line(p), "V: unterminated field attribute");
                if (cf_str_eq(token(p).text, CF_STR_LIT("offset"))) offsets = true;
                if (cf_str_eq(token(p).text, CF_STR_LIT("size")))
                    cf_die(line(p), "V: size applies to structs, not fields");
                while (kind(p) && kind(p) != ';' && kind(p) != ']') v_advance(&p->lex);
                take(p, ';');
            }
        } else v_advance(&p->lex);
    }
    return offsets;
}

static void register_record(VParser *p, bool public, bool params, bool noinit, bool heap,
                            VLayoutAttributes layout, VMemberAttributes attributes) {
    bool is_union = take(p, V_UNION);
    if (!is_union) expect(p, V_STRUCT, "'struct'");
    VToken name = expect(p, V_NAME, is_union ? "a union name" : "a struct name");
    if (name.text.len >= CF_IDENT_SIZE) cf_die(name.line, "V: record name is too long");
    uint16_t module = current_module(p);
    if (find_record(module, name.text) || find_alias(module, name.text) ||
        find_generic_record(module, name.text) >= 0)
        cf_die(name.line, "V: duplicate struct '%.*s'", CF_STR_FMT(name.text));
    uint32_t alignment = layout.alignment ? layout.alignment : 1;
    VRecord *record = NULL;
    if (take(p, '[')) {
        if (is_union) cf_die(name.line, "V: generic unions are unsupported");
        VTypeParams type_params = type_parameter_names(p);
        VGenericRecord *generic = register_generic_record(p, name, type_params, p->lex, public);
        generic->attributes = attributes;
        generic->pack = layout.pack;
        generic->alignment = alignment;
        generic->params = params;
        generic->noinit = noinit;
        generic->heap = heap;
    } else {
        record = register_concrete_record(p, name, p->lex, public);
        record->attributes = attributes;
        record->params = params;
        record->noinit = noinit;
        record->heap = heap;
        record->is_union = is_union;
        record->pack = layout.pack;
        record->alignment = alignment;
    }
    skip_implements(p);
    bool offsets = skip_record_body(p);
    if (offsets || layout.size) {
        if (!record || is_union) cf_die(name.line, "V: explicit layout requires a non-empty, non-generic V struct");
        if (layout.custom_pack) cf_die(name.line, "V: explicit layout cannot be combined with _pack");
        record->explicit_layout = true;
        record->requested_size = layout.size;
    }
}

static void local_struct_declaration(VParser *p) {
    expect(p, V_STRUCT, "'struct'");
    VToken name = expect(p, V_NAME, "a local struct name");
    if (local_record(p, name.text) || declared_type(current_module(p), name.text))
        cf_die(name.line, "V: duplicate struct '%.*s'", CF_STR_FMT(name.text));
    VRecord *record = register_concrete_record(p, name, p->lex, false);
    record->local = true;
    record->bindings = p->bindings;
    record->previous_local = p->local_record;
    p->local_record = record->type;
    record->explicit_layout = skip_record_body(p);
    layout_record(p, record);
}

static bool foreign_record_declaration(VLexer lex) {
    if (lex.token.kind != V_STRUCT) return false;
    v_advance(&lex);
    if (lex.token.kind != V_NAME || !cf_str_eq(lex.token.text, CF_STR_LIT("C"))) return false;
    v_advance(&lex);
    return lex.token.kind == '.';
}

static void register_foreign_record(VParser *p, bool c_typedef) {
    expect(p, V_STRUCT, "'struct'");
    expect(p, V_NAME, "'C' before foreign type name");
    expect(p, '.', "'.' before foreign type name");
    VToken name = expect(p, V_NAME, "a foreign type name");
    if (!c_symbol(name.text)) cf_die(name.line, "V: invalid foreign type name");
    if (kind(p) != '{') cf_die(line(p), "V: expected '{' after foreign type name");
    if (p->declaring_records) {
        if (c_typedef) {
            VType pointer = pointer_tag(name, 1, true, VT_VOID);
            pointer_types.data[pointer - VT_POINTER_BASE].c_typedef = true;
        }
        VCRecordDeclaration *data = V_RESERVE(c_records, c_records.count + 1, name.line, "V: cannot collect C record declarations");
        data[c_records.count++] = (VCRecordDeclaration){.name = name.text, .body = p->lex,
                                                        .file = p->file, .c_typedef = c_typedef};
    }
    if (skip_record_body(p)) cf_die(name.line, "V: explicit layout requires a V struct");
}

/* The tag occupies the first word, followed by space for one variant. */
static void layout_sum(VParser *p, VRecord *sum) {
    sum->alignment = 8;
    do {
        VToken variant = token(p);
        VType type = parse_type(p);
        if (sum->field_count == V_MAX_SUM_VARIANTS) cf_die(variant.line, "V: too many variants in '%s'", sum->name);
        bool repeated = false;
        for (uint8_t i = 0; i < sum->field_count; i++) {
            VField *other = &sum->fields[i];
            if (other->type != type) continue;
            /* Distinct V numeric names can share one native representation. */
            if (builtin_type(variant) && builtin_type((VToken){.text = other->name}) &&
                !cf_str_eq(variant.text, other->name)) continue;
            /* Specializing T | int with T = int leaves one runtime tag.
             * Keep the concrete spelling to diagnose further duplicates. */
            if (bound_type(p, variant.text) || bound_type(p, other->name)) {
                if (!bound_type(p, variant.text)) other->name = variant.text;
                repeated = true;
                break;
            }
            cf_die(variant.line, "V: duplicate variant '%.*s'", CF_STR_FMT(variant.text));
        }
        if (repeated) continue;
        uint32_t size;
        if (record_type(type)) {
            VRecord *member = record_of(type);
            layout_record(p, member);
            size = member->size;
        } else {
            size = cf_type_size(abi_type(type));
        }
        uint32_t alignment = storage_alignment(type);
        if (alignment > sum->alignment) sum->alignment = alignment;
        sum->has_array |= borrows_array(type);
        add_field(sum, (VField){.name = variant.text, .type = type}, variant.line);
        if (size > sum->size) sum->size = size;
    } while (take(p, '|'));
    if (sum->size > INT32_MAX - 2 * sum->alignment + 1)
        cf_die(line(p), "V: sum type layout is too large");
    for (uint32_t i = 0; i < sum->field_count; i++)
        sum->fields[i].offset = sum->alignment;
    sum->size += sum->alignment;
}

static void add_interface_member(VRecord *record, VField method, int at) {
    int index = field_index(record, method.name);
    if (index >= 0) {
        VField *previous = &record->fields[index];
        if (!previous->embedded && !method.embedded)
            cf_die(at, "V: duplicate interface method '%.*s'", CF_STR_FMT(method.name));
        if (previous->interface_field != method.interface_field ||
            previous->type != method.type || previous->mutable != method.mutable)
            cf_die(at, "V: conflicting signatures for interface method '%.*s'", CF_STR_FMT(method.name));
        previous->embedded &= method.embedded;
        previous->unsafe_call |= method.unsafe_call;
        return;
    }
    if (record->size > INT32_MAX - 16u) cf_die(at, "V: interface layout is too large");
    method.offset = record->size;
    add_field(record, method, at);
    record->size += method.interface_field ? 8 : 16;
}

static void layout_interface(VParser *p, VRecord *record) {
    expect(p, '{', "'{' after interface name");
    record->size = 16;
    record->alignment = 8;
    bool mutable = false;
    while (!take(p, '}')) {
        if (take(p, V_MUT)) {
            expect(p, ':', "':' after mut");
            mutable = true;
            continue;
        }
        bool unsafe_call = take(p, '@');
        if (unsafe_call) {
            expect(p, '[', "'[' in interface method attribute");
            expect(p, V_UNSAFE, "'unsafe' in interface method attribute");
            expect(p, ']', "']' after interface method attribute");
        }
        VLexer start = p->lex;
        VToken name = expect_member_name(p, "an interface method or embedded type name");
        if (kind(p) == '(') {
            VCallback sig = parse_callback_signature(p, NULL, true, NULL);
            VType callback = callback_tag(sig.result, sig.params, sig.count, sig.mutable_params,
                                          sig.variadic, name.line);
            add_interface_member(record, (VField){.name = name.text, .type = callback,
                                 .mutable = mutable, .unsafe_call = unsafe_call}, name.line);
        } else if (kind(p) != '.' && !isupper((unsigned char)name.text.ptr[0])) {
            if (unsafe_call) cf_die(name.line, "V: unsafe attribute requires an interface method");
            VType type = parse_type(p);
            VArrayType array = array_type(type) ? array_of(type) : (VArrayType){0};
            add_interface_member(record, (VField){.name = name.text, .type = type, .public = true,
                .interface_field = true, .mutable = mutable, .sized_string = underlying(type) == VT_STRING,
                .array_binding = array_type(type) && !array.length,
                .inline_array = array.length && !array_type(array.element)}, name.line);
        } else {
            if (unsafe_call) cf_die(name.line, "V: unsafe attribute requires an interface method");
            VType parent;
            int id = record->bindings && kind(p) != '[' && kind(p) != '.' ?
                unqualified_generic_record(p, name.text) : -1;
            if (id >= 0 && generic_records.data[id].is_interface) {
                /* In Leaf[T] { Base }, Base inherits the enclosing type arguments. */
                VTypeBindings bindings = {.params = generic_records.data[id].type_params};
                for (uint8_t i = 0; i < bindings.params.count; i++) {
                    bindings.types[i] = bound_type(p, bindings.params.names[i]);
                    if (!bindings.types[i])
                        cf_die(name.line, "V: embedded interface '%.*s' requires type arguments", CF_STR_FMT(name.text));
                }
                parent = instantiate_type(p, id, name, false, bindings);
            } else {
                p->lex = start;
                parent = parse_type(p);
            }
            if (!interface_type(parent)) cf_die(name.line, "V: an embedded interface must name an interface type");
            VRecord *embedded = record_of(parent);
            layout_record(p, embedded);
            V_RESERVE(record->parents, record->parents.count + 1, name.line, "V: cannot collect embedded interfaces");
            record->parents.data[record->parents.count++] = parent;
            for (uint32_t i = 0; i < embedded->field_count; i++) {
                VField method = embedded->fields[i];
                method.embedded = true;
                add_interface_member(record, method, name.line);
            }
        }
        take(p, ';');
    }
}

static VToken metadata_argument(VParser *p) {
    VToken argument = token(p);
    if (!take(p, V_STRING) && !take(p, V_RAWSTRING) && !take(p, V_NAME) && !take(p, V_INTEGER) &&
        !take(p, V_TRUE) && !take(p, V_FALSE) && !take(p, V_FLOAT))
        cf_die(argument.line, "V: expected an attribute value");
    return argument;
}

static void add_metadata(VParser *p, VMemberAttributes *attributes, VToken attr, VToken argument) {
    if (!attributes->count) attributes->start = (uint32_t)field_attributes.count;
    bool quoted = attr.kind == V_STRING || attr.kind == V_RAWSTRING;
    if (field_attributes.count == UINT32_MAX) cf_die(attr.line, "V: too many field attributes");
    VFieldAttribute *data = V_RESERVE(field_attributes, field_attributes.count + 1, attr.line, "V: cannot collect field attributes");
    data[field_attributes.count++] = (VFieldAttribute){.name = attr.text, .module = current_module(p), .argument = argument,
        .quoted = quoted ? attr : (VToken){0}};
    attributes->count++;
}

static bool qualified_attribute(VParser *p, VToken *name) {
    if (!take(p, '.')) return false;
    VToken member = expect(p, V_NAME, "a qualified attribute name");
    name->text = cf_str_between(name->text.ptr, member.text.ptr + member.text.len);
    return true;
}

static VToken attribute_arguments(VParser *p) {
    VToken argument = token(p);
    if (!v_skip_group(&p->lex, '(')) cf_die(argument.line, "V: unterminated attribute arguments");
    argument.text = cf_str_between(argument.text.ptr, token(p).text.ptr);
    return argument;
}

static VMemberAttributes parse_member_attributes(VParser *p, bool *required) {
    VMemberAttributes attributes = {0};
    while (take(p, '@')) {
        expect(p, '[', "'[' in field attribute");
        do {
            VToken attr = token(p);
            if (!take(p, V_STRING) && !take(p, V_RAWSTRING)) expect(p, V_NAME, "a field attribute name");
            VToken argument = {0};
            if (attr.kind == V_NAME) qualified_attribute(p, &attr);
            if (kind(p) == '(') argument = attribute_arguments(p);
            else if (required && cf_str_eq(attr.text, CF_STR_LIT("required"))) {
                *required = true;
            } else if (cf_str_eq(attr.text, CF_STR_LIT("json"))) {
                expect(p, ':', "':' after json field attribute");
                argument = token(p);
                if (!take(p, V_RAWSTRING)) expect(p, V_STRING, "a JSON field name");
            } else if (take(p, ':')) {
                argument = metadata_argument(p);
            }
            add_metadata(p, &attributes, attr, argument);
        } while (take(p, ';') && kind(p) != ']');
        expect(p, ']', "']' after field attributes");
    }
    return attributes;
}

static void register_array_field_default(VParser *p, VField *field, int at) {
    VLexer start = p->lex;
    bool dynamic_constructor = kind(p) == '[' && peek(p) == ']';
    if (kind(p) == '[' && !dynamic_constructor && !fixed_array_type_followed_by(start, '{')) {
        save_field_default(field, start);
        if (!v_skip_group(&p->lex, '[')) cf_die(at, "V: unterminated array default");
        take(p, '!');
        return;
    }
    if (underlying(parse_type(p)) != underlying(field->type))
        cf_die(at, "V: array default must match the field type");
    if (dynamic_constructor && kind(p) == '{' && peek(p) != '}') {
        save_field_default(field, start);
        skip_block(&p->lex);
        return;
    }
    expect(p, '{', "'{' after array type");
    expect(p, '}', "'}' for an empty array default");
}

static uint32_t layout_number(VToken value, const char *name, int at) {
    if (value.kind == V_INTEGER && value.text.len <= 10) {
        uint64_t number = 0;
        size_t i = 0;
        while (i < value.text.len && isdigit((unsigned char)value.text.ptr[i])) {
            number = number * 10 + (value.text.ptr[i] - '0');
            i++;
        }
        if (i == value.text.len && number <= INT32_MAX) return (uint32_t)number;
    }
    cf_die(at, "V: %s requires a non-negative decimal integer up to 2147483647", name);
}

static void layout_struct_field(VParser *p, VRecord *record, VToken field, VField member) {
    VType type = member.type;
    if (field_index(record, field.text) >= 0)
        cf_die(field.line, "V: duplicate field '%.*s'", CF_STR_FMT(field.text));
    VRecord *nested = record_type(type) ? record_of(type) : NULL;
    if (nested) layout_record(p, nested);
    CType abi = abi_type(type);
    uint32_t alignment = nested ? nested->alignment : cf_type_align(abi);
    uint32_t size = nested ? nested->size : cf_type_size(abi);
    VArrayType array = array_type(type) ? array_of(type) : (VArrayType){0};
    bool inline_array = array.length && !array_type(array.element);
    bool array_binding = member.mutable && array_type(type) && !array.length && !record->pack &&
                         !record->is_union && record->module != V_C_NAMESPACE;
    if (array_binding) size = V_ARRAY_HEADER;
    /* Preserve byte counts on V string fields. Repeated indexing of a
     * field must not scan the entire input for every bounds check. */
    if (underlying(type) == VT_STRING && !record->is_union && record->module != V_C_NAMESPACE) {
        member.sized_string = true;
        size = string_descriptor_size();
    }
    if (record->pack && array.length && !inline_array)
        cf_die(field.line, "V: nested fixed array fields in packed structs are unsupported");
    if (inline_array) {
        VType element = array.element;
        VRecord *element_record = record_type(element) ? record_of(element) : NULL;
        if (element_record) layout_record(p, element_record);
        uint64_t bytes = (uint64_t)array.length * element_stride(element);
        if (bytes > INT32_MAX) cf_die(field.line, "V: fixed array field layout is too large");
        size = (uint32_t)bytes;
        alignment = element_record ? element_record->alignment : cf_type_align(abi_type(element));
    }
    if (member.shared) {
        if (record->is_union || record->explicit_layout || record->module == V_C_NAMESPACE)
            cf_die(field.line, "V: shared fields require normal V struct storage");
        size = alignment = 8;
        inline_array = array_binding = member.sized_string = false;
    }
    bool borrowed = !member.shared && borrows_array(inline_array ? array.element : type);
    if (record->is_union && (borrowed || (!inline_array && underlying(type) != VT_STRING && !c_abi_scalar(underlying(type)) && !c_pointer(type) &&
        (!nested || nested->is_sum || nested->is_interface))))
        cf_die(field.line, "V: union fields require scalar, pointer, struct, or inline fixed-array storage without borrowed arrays");
    record->has_array |= borrowed;
    if (record->pack && alignment > record->pack) alignment = record->pack;
    uint64_t offset = record->is_union ? 0 : ((uint64_t)record->size + alignment - 1) & ~(uint64_t)(alignment - 1);
    bool positioned = false;
    for (uint32_t i = 0; i < member.attributes.count; i++) {
        const VFieldAttribute *attr = &field_attributes.data[member.attributes.start + i];
        if (!cf_str_eq(attr->name, CF_STR_LIT("offset"))) continue;
        if (!record->explicit_layout) cf_die(field.line, "V: offset requires a named V struct");
        if (positioned) cf_die(field.line, "V: duplicate offset attribute");
        positioned = true;
        offset = layout_number(attr->argument, "offset", field.line);
        if (offset < record->size) cf_die(field.line, "V: field offset overlaps a previous field");
        if (offset % alignment)
            cf_die(field.line, "V: field offset must be a multiple of %u or use @[packed]", alignment);
    }
    uint32_t record_alignment = alignment > record->alignment ? alignment : record->alignment;
    if (offset + size + record_alignment - 1 > INT32_MAX)
        cf_die(field.line, "V: struct layout is too large");
    member.name = field.text;
    member.offset = (uint32_t)offset;
    member.inline_array = inline_array;
    member.array_binding = array_binding;
    add_field(record, member, field.line);
    size += (uint32_t)offset;
    if (size > record->size) record->size = size;
    record->alignment = record_alignment;
}

static void finish_record_layout(VRecord *record) {
    if (!record->size) record->size = 1;
    record->size = align_size(record->size, record->alignment);
    if (record->requested_size) {
        if (record->requested_size < record->size || record->requested_size % record->alignment)
            cf_die(record->body.token.line, "V: struct size must be at least %u and a multiple of %u",
                   record->size, record->alignment);
        record->size = record->requested_size;
    }
    record->laid_out = true;
}

static VValue convert_anonymous(VParser *p, VType type, VValue value, int at) {
    const VRecord *to = record_of(type), *from = record_of(value.type);
    VValue result = new_record(p, type);
    for (uint32_t i = 0; i < to->field_count; i++) {
        const VField *dst = &to->fields[i], *src = &from->fields[i];
        if (!cf_str_eq(dst->name, src->name) || dst->type != src->type || dst->shared != src->shared)
            cf_die(at, "V: incompatible anonymous struct fields");
        store_field(p, result, dst, load_field(p, value, src));
    }
    return result;
}

static VRecord anonymous_shape(VParser *p, VToken start) {
    return (VRecord){.module = current_module(p), .file = p->file, .anonymous_source = start.text.ptr,
                     .is_union = start.kind == V_UNION, .alignment = 1};
}

static VRecord *intern_anonymous(VRecord *record, int at) {
    finish_record_layout(record);
    for (VType i = VT_RECORD_BASE; i < VT_RECORD_BASE + record_count; i++) {
        const VRecord *prior = record_of(i);
        if (!prior->anonymous_source || prior->module != record->module || prior->is_union != record->is_union ||
            prior->field_count != record->field_count || strncmp(prior->name, ".anonymous_", 11)) continue;
        unsigned j = 0;
        while (j < record->field_count && prior->fields[j].type == record->fields[j].type &&
               cf_str_eq(prior->fields[j].name, record->fields[j].name)) j++;
        if (j == record->field_count) {
            free(record->fields);
            return record_of(i);
        }
    }
    VRecord *saved = add_record(at);
    record->type = saved->type;
    *saved = *record;
    snprintf(saved->name, sizeof(saved->name), ".anonymous_%u", saved->type);
    return saved;
}

static VValue anonymous_literal(VParser *p, VToken start, VType expected) {
    expect(p, '{', "'{' in anonymous literal");
    if (option_type(expected)) expected = record_of(expected)->fields[0].type;
    if (record_type(expected) && record_of(expected)->anonymous_source &&
        record_of(expected)->is_union == (start.kind == V_UNION))
        return record_init(p, record_of(expected), '}', start.line);
    VRecord layout = anonymous_shape(p, start);
    VRecord *record = &layout;
    size_t base = array_items.count;
    while (!take(p, '}')) {
        if (record->is_union && record->field_count) cf_die(line(p), "V: a union literal can initialize only one field");
        VToken field = expect_member_name(p, "an anonymous field name");
        expect(p, ':', "':' after anonymous field name");
        VValue item = expression(p, 1);
        if (!item.type || result_type(item.type) || item.type == VT_NONE)
            cf_die(field.line, "V: cannot infer anonymous field type");
        VField member = {.type = item.type, .name = field.text, .mutable = true, .public = true};
        layout_struct_field(p, record, field, member);
        V_RESERVE(array_items, array_items.count + 1, field.line, "V: cannot collect anonymous fields");
        array_items.data[array_items.count++] = item;
        take(p, ',');
    }
    record = intern_anonymous(record, start.line);
    VValue result = new_record(p, record->type);
    for (uint32_t i = 0; i < record->field_count; i++)
        store_field(p, result, &record->fields[i], array_items.data[base + i]);
    array_items.count = base;
    return result;
}

static void layout_fields(VParser *p, VRecord *record) {
    skip_implements(p);
    expect(p, '{', "'{' after struct name");
    bool public_fields = false;
    bool mutable_fields = false;
    bool named_fields = false;
    while (!take(p, '}')) {
        if (kind(p) == V_NAME && peek(p) == ':' && cf_str_eq(token(p).text, CF_STR_LIT("__global"))) {
            v_advance(&p->lex);
            v_advance(&p->lex);
            public_fields = mutable_fields = true;
            continue;
        }
        bool field_public = public_fields, field_mutable = mutable_fields;
        if (kind(p) == V_PUB || kind(p) == V_MUT) {
            VLexer saved = p->lex;
            bool pub = take(p, V_PUB), mut = take(p, V_MUT);
            if (take(p, ':')) {
                public_fields = pub;
                mutable_fields = mut;
                continue;
            }
            VLexer after = p->lex;
            if (kind(p) == V_NAME) v_advance(&after);
            if (kind(p) == V_NAME && !after.newline_before && type_starts(after.token.kind) &&
                !cf_str_eq(token(p).text, CF_STR_LIT("map"))) {
                field_public |= pub;
                field_mutable |= mut;
            } else p->lex = saved;
        }
        bool volatile_field = kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("volatile"));
        if (volatile_field) v_advance(&p->lex);
        VLexer start = p->lex;
        VToken field = expect_member_name(p, "a struct field name");
        VLexer bracket = p->lex;
        bool array_field = kind(p) == '[' && v_skip_group(&bracket, '[') &&
            !bracket.newline_before && type_starts(bracket.token.kind);
        bool embedded = kind(p) == '.' || (isupper((unsigned char)field.text.ptr[0]) &&
            (line(p) != field.line || kind(p) == '}' || kind(p) == ';' || kind(p) == '=' ||
             (kind(p) == '[' && !array_field)));
        if (embedded) p->lex = start;
        bool shared = kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("shared"));
        if (shared) v_advance(&p->lex);
        CfStr spelling = token(p).text;
        VType type = parse_type(p);
        if (record->explicit_layout) {
            if (alias_type(type) || (!c_abi_scalar(type) && !int128_type(type)))
                cf_die(field.line, "V: explicit layout requires primitive fields");
        }
        VRecord *nested = record_type(type) ? record_of(type) : NULL;
        if (embedded) {
            if (named_fields) cf_die(field.line, "V: embedded types must precede named fields");
            if (!nested || nested->is_sum || nested->is_interface || nested->is_map)
                cf_die(field.line, "V: an embedded type must be a struct");
            field.text = nested->generic && !alias_type(type)
                ? generic_records.data[nested->generic - 1].name : cf_str_cstr(type_name(type));
        }
        named_fields |= !embedded;
        VField member = {.type = type, .shared = shared, .public = field_public || (embedded && nested->public), .mutable = field_mutable || embedded,
                         .embedded = embedded && !record->is_union, .name = field.text, .volatile_cell = volatile_field};
        if (take(p, '=')) {
            if (record->is_union && !record->union_default) {
                record->union_default = record->field_count + 1;
            }
            if (kind(p) == V_UNSAFE && !c_pointer(type) && !callback_type(type)) {
                save_field_default(&member, p->lex);
                v_advance(&p->lex);
                skip_block(&p->lex);
            } else if (kind(p) == V_CSTRING && c_pointer(type)) {
                save_field_default(&member, p->lex);
                v_advance(&p->lex);
            } else if (option_type(type)) {
                if (kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("none"))) {
                    v_advance(&p->lex);
                } else {
                    save_field_default(&member, p->lex);
                    p->scanning_static = true;
                    parse_static_value(p, field.text);
                    p->scanning_static = false;
                }
            } else if (underlying(type) == VT_STRING && kind(p) == V_INTERPOLATED_STRING) {
                save_field_default(&member, p->lex);
                v_advance(&p->lex);
            } else if (map_type(type)) {
                VLexer start = p->lex;
                if (kind(p) != '{' && !map_type(parse_type(p)))
                    cf_die(field.line, "V: expected a map field default");
                save_field_default(&member, start);
                skip_block(&p->lex);
            } else if (kind(p) == V_MATCH || kind(p) == V_IF) {
                save_field_default(&member, p->lex);
                bool conditional = kind(p) == V_IF;
                do {
                    if (kind(p) != '{') {
                        v_advance(&p->lex);
                        if (!inference_find_block(&p->lex)) cf_die(field.line, "V: expected field default block");
                    }
                    skip_block(&p->lex);
                } while (conditional && take(p, V_ELSE));
            } else if (sum_type(type) && (kind(p) == V_TRUE || kind(p) == V_FALSE ||
                       kind(p) == V_INTEGER || kind(p) == V_STRING)) {
                save_field_default(&member, p->lex);
                v_advance(&p->lex);
            } else if (channel_type(type)) {
                VLexer start = p->lex;
                if (underlying(parse_type(p)) != underlying(type) || kind(p) != '{')
                    cf_die(field.line, "V: expected a matching channel constructor as a field default");
                save_field_default(&member, start);
                skip_block(&p->lex);
            } else if (record_type(single_pointer_target(type)) && kind(p) == '&') {
                VLexer start = p->lex;
                VType literal = parse_type(p);
                bool concrete = interface_type(single_pointer_target(type)) && record_type(single_pointer_target(literal));
                if ((!concrete && underlying(literal) != underlying(type)) || kind(p) != '{')
                    cf_die(field.line, "V: expected a matching struct reference literal as a field default");
                save_field_default(&member, start);
                skip_block(&p->lex);
            } else if (!defer_named_field_default(p, &member, nested != NULL || array_type(type) ||
                                                   ((c_pointer(type) || callback_type(type)) &&
                                                    !cf_str_eq(token(p).text, CF_STR_LIT("nil"))))) {
                if (nested) {
                    VLexer start = p->lex;
                    VType literal = parse_type(p);
                    if (nested->is_sum) layout_record(p, nested);
                    bool accepted = nested->is_sum
                        ? sum_variant_index(nested, literal, (CfStr){0}) >= 0
                        : literal == type || (nested->is_interface && record_type(literal));
                    if (!accepted || kind(p) != '{')
                        cf_die(field.line, "V: expected a '%s' literal as a struct field default", nested->name);
                    save_field_default(&member, literal == type ? p->lex : start);
                    skip_block(&p->lex);
                } else if (array_type(type)) {
                    register_array_field_default(p, &member, field.line);
                } else {
                    register_field_default(p, &member);
                }
            }
        }
        /* byteptr and charptr share storage types with &u8 and &char but allow implicit nil. */
        member.reference = record->module != V_C_NAMESPACE && (pointer_type(type) || underlying(type) == VT_C_STRING) &&
                            !cf_str_eq(spelling, CF_STR_LIT("byteptr")) && !cf_str_eq(spelling, CF_STR_LIT("charptr"));
        member.attributes = parse_member_attributes(p, &member.required);
        layout_struct_field(p, record, field, member);
        take(p, ';');
    }
    if (record->explicit_layout && !record->field_count)
        cf_die(record->body.token.line, "V: explicit layout requires a non-empty, non-generic V struct");
}

static void layout_record(VParser *p, VRecord *record) {
    if (record->laid_out) return;
    if (record->laying_out || record->is_option || record->is_tuple)
        cf_die(line(p), "V: recursive layout for '%s'", record->name);
    record->laying_out = true;
    VLexer after = p->lex;
    uint16_t file = p->file, bindings = p->bindings;
    VComptimeFrame *frame = p->comptime_frame;
    const char *path = g_cf.diagnostic_file;
    p->file = record->file;
    p->bindings = record->bindings;
    p->comptime_frame = NULL;
    p->lex = record->body;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    VType first = VT_RECORD_BASE + record_count;
    if (record->is_sum) layout_sum(p, record);
    else if (record->is_interface) layout_interface(p, record);
    else layout_fields(p, record);
    finish_record_layout(record);
    record->laying_out = false;
    if (record->is_interface) {
        for (VType i = first; i < VT_RECORD_BASE + record_count; i++) {
            VRecord *nested = record_of(i);
            if (!nested->laid_out && (nested->is_tuple || nested->is_option))
                layout_return_record(p, nested, line(p));
        }
    }
    if (p->load_builtin_declarations) check_implements(p, record);
    p->lex = after;
    p->file = file;
    p->bindings = bindings;
    p->comptime_frame = frame;
    g_cf.diagnostic_file = path;
}

static VType option_tag(VParser *p, VType payload, int at) {
    for (VType type = VT_RECORD_BASE; type < VT_RECORD_BASE + record_count; type++) {
        const VRecord *option = record_of(type);
        if (option->is_option && option->fields[0].type == payload) return type;
    }

    VRecord *option = add_record(at);
    *option = (VRecord){.type = option->type, .module = V_MAX_MODULES, .public = true,
                        .is_sum = true, .is_option = true};
    int n = snprintf(option->name, sizeof(option->name), "?%s", payload ? type_name(payload) : "");
    if (n < 0 || (size_t)n >= sizeof(option->name)) cf_die(at, "V: option type name is too long");
    add_field(option, (VField){.type = payload, .mutable = true}, at);
    layout_return_record(p, option, at);
    return record_tag(option);
}

#include "declarations.inc"

/* A method value can keep the address of its receiver. Mark candidate
 * locals before allocating their storage, just as for an explicit &. */
static bool borrows_method_receiver(VLexer path, bool *escapes_binding) {
    if (path.token.kind != '.') return false;
    v_advance(&path);
    VToken member = path.token;
    if (member.kind != V_NAME) return false;
    v_advance(&path);
    bool call = path.token.kind == '(';
    if (call && cf_str_eq(member.text, CF_STR_LIT("map"))) {
        v_advance(&path);
        *escapes_binding = maps_element_address(path);
        return *escapes_binding;
    }
    for (uint16_t link = function_heads[cf_str_hash(member.text) % MAX_CORES]; link; link = function_next[link - 1]) {
        const VFunction *fn = &functions[link - 1];
        if (!fn->receiver || !cf_str_eq(member.text, fn->name)) continue;
        if (call && !uses_mutable_cell(fn->receiver)) continue;
        if (fn->borrow_receiver || parameter_bit(fn->mutable_params, 0)) return true;
    }
    return false;
}

/* A callee can capture a mutable parameter or forward it to another
 * function that does. Keep those arguments alive beyond the caller. */
static bool may_retain_mutable_arguments(CfStr name, unsigned depth_limit, uint32_t visit) {
    for (uint16_t link = function_heads[cf_str_hash(name) % MAX_CORES]; link; link = function_next[link - 1]) {
        VFunction *fn = &functions[link - 1];
        if (fn->mutable_visit == visit || !cf_str_eq(name, fn->name) || !has_mutable_parameters(fn->mutable_params))
            continue;
        fn->mutable_visit = visit;
        VLexer lex = fn->body;
        if (lex.token.kind != '{' || !depth_limit) return true;
        unsigned depth = 0;
        const char *captures = NULL;
        do {
            VToken token = lex.token;
            if (token.kind == '{') depth++;
            if (token.kind == '}') depth--;
            v_advance(&lex);
            if (token.kind == V_FN && lex.token.kind == '[') {
                VLexer end = lex;
                if (v_skip_group(&end, '[')) captures = end.token.text.ptr;
            }
            if (token.kind == V_NAME && lex.token.kind == '(' &&
                may_retain_mutable_arguments(token.text, depth_limit - 1, visit)) return true;
            if (token.kind != V_MUT || !captures || token.text.ptr >= captures || lex.token.kind != V_NAME) continue;
            for (unsigned i = 0; i < fn->param_count; i++)
                if (parameter_bit(fn->mutable_params, i) && cf_str_eq(lex.token.text, function_parameter_name(fn, i)))
                    return true;
        } while (depth && lex.token.kind);
    }
    return false;
}

/* The sender can keep writing through a local array after handing its
 * header to a channel, closure or interface. Retain the backing before its first use,
 * including locals inside composite literals such as [Batch{items: rows}]. */
static const char *send_operand_end(VLexer end) {
    if (end.token.kind == V_NAME) {
        v_advance(&end);
        if (end.token.kind != '{' || end.newline_before) return end.token.text.ptr;
    }
    if (end.token.kind == '[' || end.token.kind == '{' || end.token.kind == '(')
        if (v_skip_group(&end, end.token.kind)) return end.token.text.ptr;
    return NULL;
}

/* A call can implicitly take the address of a scalar, even through
 * several levels of indirection. Reserve its cell before the first use. */
static void inspect_reference_arguments(CfStr name, VLexer open) {
    for (uint16_t link = function_heads[cf_str_hash(name) % MAX_CORES]; link; link = function_next[link - 1]) {
        const VFunction *fn = &functions[link - 1];
        if (!cf_str_eq(name, fn->name) || !has_mutable_parameters(fn->reference_params)) continue;
        VLexer arg = open;
        for (unsigned i = fn->receiver != VT_VOID; i < fn->param_count; i++) {
            v_advance(&arg);
            VToken first = arg.token;
            VType type = underlying(fn->params[i]);
            if (first.kind == V_NAME && parameter_bit(fn->reference_params, i) && pointer_type(type) &&
                uses_mutable_cell(pointer_types.data[type - VT_POINTER_BASE].target)) {
                VLexer end = arg;
                v_advance(&end);
                if (end.token.kind == ',' || end.token.kind == ')')
                    mark_addressed_name(first)->explicit_address = true;
            }
            while (arg.token.kind && arg.token.kind != ',' && arg.token.kind != ')') {
                int k = arg.token.kind;
                if (k == '[' || k == '(' || k == '{') {
                    if (!v_skip_group(&arg, k)) return;
                } else v_advance(&arg);
            }
            if (arg.token.kind != ',') break;
        }
    }
}

static unsigned inspect_body_tokens(uint16_t module, VLexer lex, const char *expression_end, const char **closing) {
    unsigned depth = 0, count = 0;
    const char *interface_operand = NULL;
    const char *captures_end = NULL, *spawn_end = NULL, *send_end = NULL, *retained_end = NULL;
    do {
        if (lex.token.kind == '{') depth++;
        if (lex.token.kind == '}') depth--;
        if (closing && !depth) {
            *closing = lex.next;
            break;
        }
        /* The lexer emits one token for the whole string. Include references
         * in each embedded expression when deciding which locals to retain. */
        if (lex.token.kind == V_INTERPOLATED_STRING) {
            const char *s = lex.token.text.ptr + 1, *end = s + lex.token.text.len - 2;
            while (s < end) {
                if (*s == '$' && s[1] == '{') {
                    VLexer inner = {.next = s + 1, .token.line = lex.token.line};
                    v_advance(&inner);
                    count += inspect_body_tokens(module, inner, NULL, &s);
                } else s += *s == '\\' ? 2 : 1;
            }
        }
        VToken previous = lex.token;
        bool defer = lex.token.kind == V_DEFER;
        bool address = lex.token.kind == '&', mut_argument = lex.token.kind == V_MUT;
        v_advance(&lex);
        if (previous.kind == V_NAME && cf_str_eq(previous.text, CF_STR_LIT("__addr")) && lex.token.kind == '(') {
            address = true;
            v_advance(&lex);
        }
        if (defer && lex.token.kind == '(') count++;
        if (previous.kind == V_SPAWN && lex.token.kind == V_NAME) {
            VLexer end = lex;
            while (end.token.kind == V_NAME || end.token.kind == '.') v_advance(&end);
            if (end.token.kind == '[') v_skip_group(&end, '[');
            if (end.token.kind == '(' && v_skip_group(&end, '(')) spawn_end = end.token.text.ptr;
        }
        if (previous.kind == V_FN && lex.token.kind == '[') {
            VLexer end = lex;
            if (v_skip_group(&end, '[')) captures_end = end.token.text.ptr;
        }
        if (lex.token.kind == V_ARROW && (previous.kind == V_NAME || previous.kind == ']' || previous.kind == ')')) {
            VLexer rhs = lex;
            v_advance(&rhs);
            send_end = send_operand_end(rhs);
        } else if (previous.kind == V_NAME && lex.token.kind == '(') {
            inspect_reference_arguments(previous.text, lex);
            static uint32_t visit;
            if ((!retained_end || previous.text.ptr >= retained_end) &&
                may_retain_mutable_arguments(previous.text, 16, ++visit)) {
                VLexer end = lex;
                if (v_skip_group(&end, '(')) retained_end = end.token.text.ptr;
            }
            VRecord *cast = isupper((unsigned char)previous.text.ptr[0]) ? find_record(module, previous.text) : NULL;
            /* A mutable interface field can keep a reference to this
             * binding even when the interface leaves the current scope. */
            if (cast && cast->is_interface && interface_has_mutable_field(cast)) {
                VLexer operand = lex;
                v_advance(&operand);
                if (operand.token.kind == V_NAME) interface_operand = operand.token.text.ptr;
            }
            if ((cast && cast->is_interface) || cf_str_eq(previous.text, CF_STR_LIT("try_push")))
                send_end = send_operand_end(lex);
        }
        if (previous.kind == V_NAME && lex.token.kind != ':' &&
            ((send_end && previous.text.ptr < send_end) || (captures_end && previous.text.ptr < captures_end)) &&
            !array_escapes(previous.text)) {
            V_RESERVE(escaping_arrays, escaping_arrays.count + 1, previous.line, "V: cannot collect escaping arrays");
            escaping_arrays.data[escaping_arrays.count++] = previous.text;
        }
        bool escapes_binding = mut_argument && ((spawn_end && previous.text.ptr < spawn_end) ||
                                              (retained_end && previous.text.ptr < retained_end));
        bool capture = mut_argument && captures_end && previous.text.ptr < captures_end;
        bool receiver = previous.kind == V_NAME &&
            (previous.text.ptr == interface_operand || borrows_method_receiver(lex, &escapes_binding));
        if (receiver || address || (mut_argument && lex.token.kind == V_NAME)) {
            VLexer after = lex;
            VToken name = receiver ? previous : lex.token;
            bool field = false;
            bool direct = false, member_address = false;
            if (address) {
                if (lex.token.kind == V_NAME) {
                    v_advance(&after);
                    member_address = after.token.kind == '.';
                    direct = after.token.kind != '[' && after.token.kind != '.' && after.token.kind != '(';
                    after = lex;
                }
                if (!scan_address_path(&after, &name, &field, 0)) {
                    /* &(value as Variant) points into the original sum storage. */
                    if (lex.token.kind != '(' || after.token.kind != V_AS || name.kind != V_NAME) continue;
                    field = true;
                }
            } else if (!receiver) {
                v_advance(&after);
                if (!capture && after.token.kind != ')' && after.token.kind != ',') continue;
            }
            VAddressedName *known = mark_addressed_name(name);
            known->field |= field;
            known->explicit_address |= address;
            known->mutable_capture |= capture;
            known->escapes_binding |= escapes_binding;
            known->direct |= direct;
            known->member_address |= member_address;
        }
    } while (expression_end ? lex.token.text.ptr != expression_end && lex.token.kind : depth);
    return count;
}

static unsigned inspect_function_body(uint16_t module, VLexer lex, const char *expression_end) {
    addressed_names.count = 0;
    escaping_arrays.count = 0;
    return inspect_body_tokens(module, lex, expression_end, NULL);
}

static void lower_function_defer_exit(VParser *p) {
    mark(p, p->return_label);
    /* V drains each defer(fn) site in reverse source order, once per
     * registration, using the bindings' values when the function exits. */
    for (unsigned i = p->function_defer_count; i; i--) {
        uint16_t counter = p->function_defer_base + (uint16_t)(i - 1);
        uint32_t again = label(p), done = label(p);
        mark(p, again);
        VValue remaining = read_slot(p, VT_INT, counter);
        branch(p, OP_BRZ, remaining.wire, done);
        write_slot(p, counter, int_op(p, OP_SUB, remaining, constant(p, VT_INT, 1)));
        replay_defer(p, p->function_defers[i - 1]);
        jump(p, again);
        mark(p, done);
    }
    /* Each return resumes with the lexical cleanup for its own scope. */
    VValue resume = read_slot(p, VT_INT, p->resume_slot);
    for (unsigned i = 0; i + 1 < p->return_count; i++) {
        VValue matches = compare(p, CC_EQ, resume, constant(p, VT_INT, i));
        branch(p, OP_BRNZ, matches.wire, p->return_targets[i]);
    }
    if (p->return_count) jump(p, p->return_targets[p->return_count - 1]);
}

static uint32_t reserve_global_storage(VType type, uint32_t size, int at) {
    if (g_cf.global_count >= MAX_GLOBALS) cf_die(at, "V: too many constants requiring storage");
    CType abi = abi_type(type);
    uint32_t alignment = storage_alignment(type);
    uint32_t offset = align_size(g_cf.data_used, alignment);
    if ((uint64_t)offset + size > DATA_ARENA_SIZE) cf_die(at, "V: constant storage is full");
    uint32_t id = g_cf.global_count++;
    GlobalVar *global = &g_cf.globals[id];
    *global = (GlobalVar){.type = abi, .data_off = offset, .byte_size = size, .is_static = true,
                          .alignment = alignment};
    snprintf(global->name, sizeof(global->name), ".Lcf_v_const_%u", id);
    memset(g_cf.data_arena + g_cf.data_used, 0, offset + size - g_cf.data_used);
    g_cf.data_used = offset + size;
    return offset;
}

static void initialize_scalar_storage(VType type, uint32_t offset, VScalar value) {
    uint64_t bits;
    if (type == VT_F32) {
        float narrow = (float)value.real;
        uint32_t packed;
        memcpy(&packed, &narrow, sizeof(packed));
        bits = packed;
    } else if (type == VT_F64) {
        memcpy(&bits, &value.real, sizeof(bits));
    } else {
        bits = (uint64_t)value.integer;
    }
    if (bits) {
        memcpy(g_cf.data_arena + offset, &bits, cf_type_size(abi_type(type)));
        cf_record_global_initializer((GlobalInit){offset, field_memory(type), INIT_VALUE, 0, (int64_t)bits});
    }
}

static bool global_initializer_type(VType type) {
    return indirect_result(type) || array_type(type) || channel_type(type) || callback_type(type) || underlying(type) == VT_STRING ||
           (type != VT_VOID && c_abi_type(type));
}

static bool global_initializer_body(const VGlobal *global) {
    return global->initialize_default || global->expression.token.kind;
}

static bool global_needs_default(VType type, bool runtime) {
    if (channel_type(type)) return runtime;
    if (result_type(type)) return true;
    if (underlying(type) == VT_STRING) return true;
    if (array_type(type)) {
        VArrayType array = array_of(type);
        if (!array.length) return runtime;
        type = array.element;
        /* Nested arrays use header pointers, even when their length is zero. */
        if (array_type(type) || underlying(type) == VT_STRING ||
            (enum_type(type) && enum_default_value(type))) return true;
    }
    return record_type(type) && !option_type(type);
}

static uint32_t reserve_v_global(VType type, int at) {
    if (result_type(type)) {
        uint32_t alignment;
        uint32_t size = result_storage_size(type, &alignment);
        VType payload = result_payload_type(type);
        return reserve_global_storage(storage_alignment(payload) < alignment ? VT_POINTER : payload, size, at);
    }
    if (array_type(type)) {
        VArrayType array = array_of(type);
        if (!array.length) return reserve_global_storage(type, V_ARRAY_HEADER, at);
        uint32_t stride = element_stride(array.element);
        if (array.length > DATA_ARENA_SIZE / stride)
            cf_die(at, "V: global array length out of range");
        return reserve_global_storage(array.element, array.length * stride, at);
    }
    uint32_t size = record_type(type) ? record_of(type)->size : cf_type_size(abi_type(type));
    return reserve_global_storage(type, size, at);
}

static VType global_expression_type(VParser *p, const VGlobal *global) {
    if (global->type || !global->expression.token.kind) return global->type;
    VLexer expr = global->expression;
    uint16_t file = p->file;
    p->file = global->file;
    VType type = inference_expression(p, &expr, 1, 0).type;
    p->file = file;
    return type;
}

static void prepare_globals(VParser *p) {
    for (size_t i = 0; i < globals.count; i++) {
        VGlobal *global = &globals.data[i];
        g_cf.diagnostic_file = p->program->files[global->file].path;
        if (global->c_extern) {
            global->c_address = declare_external_var(p, global->name, global->type, global->line);
            continue;
        }
        if (global->c_initializer.kind) {
            const char *path = g_cf.diagnostic_file ? g_cf.diagnostic_file : p->program->root;
            char full[PATH_MAX];
            if (realpath(path, full)) path = full;
            char symbol[CF_IDENT_SIZE];
            snprintf(symbol, sizeof(symbol), "__cf_v_g_%08x_%08x",
                     cf_str_hash(cf_str_cstr(path)), cf_str_hash(global->name));
            global->c_address = declare_external(p, cf_str_cstr(symbol), global->type, NULL, 0, false);
            continue;
        }
        if (!global->initializer.kind && !global->expression.token.kind) {
            global->initialize_default = !global->initial.type && global_needs_default(global->type, has_runtime() || p->tests);
            if (!global->initialize_default &&
                ((array_type(global->type) && !global->initial.type) ||
                 (option_type(global->type) && (!global->initial.type || global->initial.type == VT_NONE)))) {
                global->offset = reserve_v_global(global->type, global->line);
                continue;
            }
        }
        if ((global->initializer.kind || global_initializer_body(global)) && !has_runtime() && !p->tests)
            cf_die(global->line, "V: runtime global initializers need an application or test entry point");
        if (global->initializer.kind) {
            int id = find_function(p, global->module, global->initializer.text, VT_VOID);
            if (id < 0 || id == g_cf.main_core_id || functions[id].param_count || functions[id].result == VT_VOID)
                cf_die(global->line, "V: a global initializer must be a parameterless function returning a value");
            global->initializer_id = (uint16_t)id;
            if (!global->type) global->type = functions[id].result;
        } else if (global->expression.token.kind && !global->type) {
            global->type = global_expression_type(p, global);
        }
        if (global->initializer.kind || global_initializer_body(global)) {
            VType type = global->type;
            VType result = global->initializer.kind ? functions[global->initializer_id].result : type;
            if (!global_initializer_type(type) || !global_initializer_type(result))
                cf_die(global->line, "V: unsupported global initializer for '%s'", type_name(type));
            global->offset = reserve_v_global(type, global->line);
            if (global_initializer_body(global)) {
                if (g_cf.core_count == MAX_CORES) cf_die(global->line, "V: too many global initializer functions");
                uint16_t id = (uint16_t)g_cf.core_count++;
                global->initializer_id = id;
                functions[id] = (VFunction){0};
                IPCore *core = &g_cf.cores[id];
                cf_reset_core(core);
                snprintf(core->name, sizeof(core->name), ".Lcf_v_global_init_%u", id);
                core->is_static = true;
                core->ret_type = abi_type(VT_VOID);
            }
            continue;
        } else if (!global->type) {
            global->type = global->initial.type;
        }
        VType base = underlying(global->type);
        if (base == VT_VOID || callback_type(base) || !c_abi_type(base))
            cf_die(global->line, "V: unsupported global type '%s'", type_name(global->type));
        CType abi = abi_type(base);
        uint32_t size = cf_type_size(abi);
        global->offset = reserve_global_storage(global->type, size, global->line);
        VStaticValue initial = global->initial;
        if (c_pointer(base) && (initial.type == VT_INT || initial.type == VT_POINTER) &&
            !initial.value.integer && accepts_c_null(&p->program->files[global->file])) initial.type = base;
        if (initial.type && initial.type != base) {
            if (initial.type != VT_INT || base == VT_BOOL || c_pointer(base) ||
                ((base == VT_USIZE || base == VT_U32) && initial.value.integer < 0) ||
                (narrow_integer(base) && !fits_narrow_integer(base, initial.value.integer, false)))
                cf_die(global->line, "V: expected a %s global initializer", type_name(global->type));
            initial = cast_static_value(initial, base, global->line);
        }
        if (!initial.type && enum_type(global->type))
            initial.value.integer = enum_default_value(global->type);
        initialize_scalar_storage(base, global->offset, initial.value);
    }
}

static void store_global_initializer(VParser *p, const VGlobal *global, VValue value) {
    VType type = global->type;
    VValue address = global_address(p, global);
    if (result_type(type)) {
        address.type = type;
        store_result(p, address, value, true, global->line);
        return;
    }
    value = coerce(p, type, value, global->line, false);
    bool fixed = array_type(type) && array_of(type).length;
    VValue owner = {0};
    /* Fixed globals hold their elements inline. Any backing storage must outlive startup. */
    if (borrows_array(fixed ? array_of(type).element : type)) {
        owner = application_allocations(p, global->line);
        value = transfer_array_value(p, value, owner);
    }
    if (array_type(type) && !fixed) {
        address.type = type;
        store_array_binding(p, address, value, owner);
    } else {
        store_field(p, address, &(VField){.type = type, .inline_array = fixed}, value);
    }
}

static void lower_global_initializer(VParser *p, const VGlobal *global) {
    p->core = &g_cf.cores[global->initializer_id];
    p->core->start_node = g_cf.node_count;
    p->file = global->file;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    p->lex = global->expression;
    if (CF_DEBUG) cf_debug_location(g_cf.diagnostic_file, global->line);
    if (global->initialize_default) p->lex.token.line = global->line;
    p->local = -1;
    p->bindings = 0;
    p->result_type = VT_VOID;
    p->in_constant = true;
    begin_array_scope(p);
    VValue value;
    if (!global->initialize_default) value = typed_expression(p, 1, global->type);
    else if (result_type(global->type)) value = (VValue){.type = VT_NONE};
    else value = default_value(p, global->type);
    store_global_initializer(p, global, value);
    end_array_scope(p);
    p->in_constant = false;
    emit(p, OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
}

static VValue program_arguments(VParser *p) {
    if (g_cf.main_core_id < 0 && !p->tests)
        cf_die(line(p), "V: arguments() requires a V application or test entry point");
    VType type = array_tag(VT_STRING, 0, line(p));
    if (p->arguments_offset == UINT32_MAX)
        p->arguments_offset = reserve_global_storage(type, V_ARRAY_HEADER, line(p));
    uint16_t wire = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p->arguments_offset);
    return (VValue){.type = type, .wire = wire};
}

static VType infer_constant_type(VParser *p, VConstant *value) {
    if (value->aliased_constant) value = &constants.data[value->aliased_constant - 1];
    if (value->type) return value->type;
    if (value->initializer.kind) {
        int id = find_function(p, value->module, value->initializer.text, VT_VOID);
        if (id < 0 || id == g_cf.main_core_id || functions[id].param_count || functions[id].result == VT_VOID)
            cf_die(value->initializer.line, "V: constant initializer must be a parameterless function returning a value");
        return functions[id].result;
    }
    if (value->resolving)
        cf_die(value->expression.token.line, "V: circular reference in constant '%.*s'", CF_STR_FMT(value->name));
    value->resolving = true;
    enter(p);
    uint16_t file = p->file;
    VLexer after = p->lex;
    const char *path = g_cf.diagnostic_file;
    p->file = value->file;
    p->lex = value->expression;
    const VFile *scope = &p->program->files[p->file];
    g_cf.diagnostic_file = scope->path;
    VType type;
    if (kind(p) == '&' || kind(p) == V_UNSAFE || kind(p) == '[' || kind(p) == '{' ||
        kind(p) == '(' || kind(p) == V_IF) {
        VLexer operand = p->lex;
        type = inference_expression(p, &operand, 1, 0).type;
        if (!type) cf_die(line(p), "V: cannot infer constant initializer type");
        goto inferred;
    }
    VToken name = expect(p, V_NAME, "a constant initializer");
    int module = -1;
    const VConstant *local = current_module_constant(p, name.text, &p->lex);
    if (local) {
        type = infer_constant_type(p, &constants.data[local - constants.data]);
        goto suffix;
    }
    if (kind(p) == '.') {
        const VGlobal *global = visible_global(p, name.text);
        if (global) {
            type = global_expression_type(p, global);
            goto suffix;
        }
        module = cf_str_eq(name.text, CF_STR_LIT("C")) ? V_C_NAMESPACE : v_find_import(scope, name.text, false);
    }
    if (module < 0 && kind(p) == '.' && cf_str_eq(name.text, p->program->modules[current_module(p)].name))
        module = current_module(p);
    bool qualified = module >= 0;
    if (module >= 0) {
        expect(p, '.', "'.' in qualified initializer");
        name = expect(p, V_NAME, "a qualified initializer name");
    } else {
        module = current_module(p);
    }
    VToken owner = {0};
    int owner_module = -1;
    VType receiver = VT_VOID;
    if (module != V_C_NAMESPACE && dotted_call(p->lex)) {
        owner = name;
        const VConstant *target = accessible_constant(p, module, owner);
        if (target) receiver = infer_constant_type(p, &constants.data[target - constants.data]);
        else owner_module = qualified ? module : type_member_module(p, owner.text);
        v_advance(&p->lex);
        name = expect_member_name(p, "a static method name");
    }

    int generic = !owner.kind && type_application_followed_by(p->lex, '(')
        ? specialize_function(p, (uint16_t)module, name, VT_VOID, true) : -1;
    if (kind(p) == '(') {
        if (generic >= 0) {
            type = functions[generic].result;
        } else if (module == V_C_NAMESPACE) {
            type = c_alias_type(p, name);
            if (!type) {
                const VForeign *function = resolve_foreign_call(p, name);
                if (!function || function->constant)
                    cf_die(name.line, "V: undeclared C function '%.*s'", CF_STR_FMT(name.text));
                type = function->result;
            }
        } else if (owner.kind || !(type = call_cast_type(p, name, (uint16_t)module))) {
            int id = -1;
            if (receiver) {
                id = find_method(p, (VValue){.type = receiver}, name, true);
            } else if (owner.kind) {
                if (owner_module >= 0) id = find_static_method(p, (uint16_t)owner_module, owner, name, false);
            } else {
                id = find_function(p, (uint16_t)module, name.text, VT_VOID);
            }
            if (id < 0 && !owner.kind && module == current_module(p)) {
                int imported = v_find_import(scope, name.text, true);
                if (imported >= 0) id = find_function(p, (uint16_t)imported, name.text, VT_VOID);
                else if (!qualified) id = register_vlib_function(p, VT_VOID, name);
            }
            VType enumeration = id < 0 && owner_module >= 0 ? accessible_alias(p, owner_module, owner) : VT_VOID;
            if (enum_type(enumeration) && cf_str_eq(name.text, CF_STR_LIT("from")))
                type = result_tag(enumeration, name.line);
            else if (enum_type(enumeration) && cf_str_eq(name.text, CF_STR_LIT("from_string")))
                type = option_tag(p, enumeration, name.line);
            else {
                if (id < 0 || id == g_cf.main_core_id)
                    cf_die(name.line, "V: unknown constant initializer function '%.*s'", CF_STR_FMT(name.text));
                type = functions[id].result;
            }
        }
        v_advance(&p->lex);
        skip_constant_args(p);
        if (result_type(type) && take(p, '!')) type = result_payload_type(type);
        else if (option_type(type) && take(p, '?')) type = record_of(type)->fields[0].type;
        else if (take(p, V_OR_BLOCK)) {
            if (option_type(type)) type = record_of(type)->fields[0].type;
            else if (result_type(type)) type = result_payload_type(type);
            else cf_die(name.line, "V: or requires a result or option value");
            skip_constant_fallback(p);
        }
    } else if (kind(p) == '{') {
        type = named_type(p, (uint16_t)module, name);
        if (!type) cf_die(name.line, "V: unknown initializer type '%.*s'", CF_STR_FMT(name.text));
        skip_block(&p->lex);
    } else {
        const VConstant *target = accessible_constant(p, module, name);
        if (!target && module == current_module(p))
            target = accessible_constant(p, v_find_import(scope, name.text, true), name);
        if (!target) cf_die(name.line, "V: unknown constant '%.*s'", CF_STR_FMT(name.text));
        type = infer_constant_type(p, &constants.data[target - constants.data]);
    }
suffix:
    while (kind(p) == '.' || kind(p) == '(') {
        if (take(p, '(')) {
            if (!callback_type(type)) cf_die(name.line, "V: constant call requires a function");
            type = callback_of(type)->result;
            skip_constant_args(p);
            continue;
        }
        v_advance(&p->lex);
        VToken member = expect(p, V_NAME, "a constant field name");
        if (take(p, '(')) {
            int method = find_method(p, (VValue){.type = type}, member, true);
            if (method < 0) cf_die(member.line, "V: unknown constant initializer method '%.*s'", CF_STR_FMT(member.text));
            type = functions[method].result;
            skip_constant_args(p);
            continue;
        }
        if ((array_type(type) || underlying(type) == VT_STRING) && cf_str_eq(member.text, CF_STR_LIT("len"))) {
            type = VT_INT;
            continue;
        }
        if (!record_type(type)) cf_die(member.line, "V: constant field access requires a struct");
        const VRecord *record = record_of(type);
        VField field;
        const VRecord *owner = select_field(record, member, &field);
        if (!owner) cf_die(member.line, "V: unknown field '%.*s' of '%s'", CF_STR_FMT(member.text), record->name);
        check_field_access(p, owner, &field, member.line);
        type = field.type;
    }
    if (kind(p) == '[') {
        type = path_value_type(p, type, &p->lex, true);
        if (!type) cf_die(name.line, "V: invalid constant subscript");
    }
    if (static_infix(kind(p)) && !(kind(p) == '+' && type == VT_STRING)) {
        type = infer_infix_result(p, &p->lex, 1, 0, (VNumericOperand){.type = type}).type;
        if (!type) cf_die(name.line, "V: cannot infer constant initializer type");
    }
inferred:
    value->type = type;
    value->resolving = false;
    p->file = file;
    p->lex = after;
    g_cf.diagnostic_file = path;
    p->depth--;
    return type;
}

static void prepare_constant_getters(VParser *p) {
    for (size_t i = 0; i < constants.count; i++) {
        VConstant *value = &constants.data[i];
        VToken initializer = value->initializer;
        if (!initializer.kind) continue;
        g_cf.diagnostic_file = p->program->files[value->file].path;
        if (!has_runtime() && !p->tests)
            cf_die(initializer.line, "V: runtime constants need a V application or test entry point");
        int id = find_function(p, value->module, initializer.text, VT_VOID);
        if (id < 0 && cf_str_eq(initializer.text, CF_STR_LIT("arguments"))) {
            value->initializer.kind = 0;
            value->process_arguments = true;
            value->type = array_tag(VT_STRING, 0, initializer.line);
            if (value->markused && p->arguments_offset == UINT32_MAX)
                p->arguments_offset = reserve_global_storage(value->type, V_ARRAY_HEADER, initializer.line);
            continue;
        }
        if (id < 0 || id == g_cf.main_core_id || functions[id].param_count ||
            functions[id].result == VT_VOID)
            cf_die(initializer.line, "V: constant initializer must be a parameterless function returning a value");
        value->initializer_id = (uint16_t)id;
        value->type = functions[id].result;
    }
    for (size_t i = 0; i < constants.count; i++) {
        VConstant *value = &constants.data[i];
        if (!runtime_constant(value)) continue;
        int at = value->expression.token.kind ? value->expression.token.line : value->initializer.line;
        g_cf.diagnostic_file = p->program->files[value->file].path;
        if (!has_runtime() && !p->tests)
            cf_die(at, "V: runtime constants need a V application or test entry point");
        VType type = infer_constant_type(p, value);
        if (type == VT_VOID || result_type(type))
            cf_die(at, "V: constant initializer must yield a value");
        uint32_t size = record_type(type) ? record_of(type)->size : cf_type_size(abi_type(type));
        value->value_offset = reserve_global_storage(type, size, at);
        value->state_offset = reserve_global_storage(VT_BYTE, 1, at);
        if (g_cf.core_count == MAX_CORES) cf_die(at, "V: too many constant initializer functions");
        value->getter = (uint16_t)g_cf.core_count++;
        functions[value->getter] = (VFunction){0};
        IPCore *core = &g_cf.cores[value->getter];
        cf_reset_core(core);
        snprintf(core->name, sizeof(core->name), ".Lcf_v_const_get_%u", value->getter);
        core->is_static = true;
        core->ret_type = abi_type(value->type);
    }
}

static void lower_constant_getter(VParser *p, const VConstant *value) {
    VConstant entry = *value;
    value = &entry;
    p->bindings = 0;
    p->noreturn = false;
    p->file = value->file;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    if (value->expression.token.kind) p->lex = value->expression;
    else p->lex.token = value->initializer;
    p->local = -1;
    p->loop = NULL;
    p->result_type = VT_VOID;
    p->expected_enum = VT_VOID;
    p->unsafe = p->direct_array_access = false;
    p->defer_count = p->root_defer_count = p->function_defer_count = 0;
    p->block_depth = 1;
    p->in_constant = true;
    p->reuse_slot = p->reuse_end = 0;
    p->core = &g_cf.cores[value->getter];
    if (CF_DEBUG) cf_debug_location(g_cf.diagnostic_file, p->lex.token.line);
    p->core->start_node = g_cf.node_count;
    begin_array_scope(p);
    uint16_t state = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, value->state_offset);
    uint16_t address = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, value->value_offset);
    uint16_t current = emit(p, OP_MEM_LD, FLAG_PURE, MEM_U8, state, WIRE_NONE, WIRE_NONE, 0);
    VValue busy = constant(p, VT_INT, 1), done = constant(p, VT_INT, 2);
    VValue status = {.type = VT_INT, .wire = current};
    uint32_t load = label(p), initialize = label(p);
    branch(p, OP_BRNZ, compare(p, CC_EQ, status, done).wire, load);
    branch(p, OP_BRZ, current, initialize);
    failure_exit(p, "V panic: ", string_constant(p, "circular constant initialization"));
    emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    mark(p, initialize);
    emit(p, OP_MEM_ST, 0, MEM_U8, state, WIRE_NONE, busy.wire, 0);
    VValue result = value->expression.token.kind ? typed_expression(p, 1, value->type)
        : invoke(p, OP_CORE_CALL, value->initializer_id, value->type, NULL, 0);
    result = coerce(p, value->type, result, line(p), false);
    if (borrows_array(result.type))
        result = transfer_array_value(p, result, application_allocations(p, line(p)));
    uint8_t memory = field_memory(value->type), attrs = flags(value->type);
    bool record = record_type(value->type);
    if (record) copy_record(p, (VValue){.type = value->type, .wire = address}, result);
    else emit(p, OP_MEM_ST, attrs, memory, address, WIRE_NONE, result.wire, 0);
    emit(p, OP_MEM_ST, 0, MEM_U8, state, WIRE_NONE, done.wire, 0);
    mark(p, load);
    uint16_t wire = record ? address
        : emit(p, OP_MEM_LD, FLAG_PURE | attrs, memory, address, WIRE_NONE, WIRE_NONE, 0);
    end_array_scope(p);
    emit(p, OP_RET, attrs, 0, wire, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
    p->block_depth = 0;
    p->in_constant = false;
}

typedef struct {
    uint16_t modules[V_MAX_MODULES], module_count;
    bool seen_module[V_MAX_MODULES];
    bool seen_core[MAX_CORES];
    VType constant_getter[MAX_CORES];
} VStartup;

static void order_module_init(const VProgram *program, uint16_t module, VStartup *startup) {
    if (startup->seen_module[module]) return;
    startup->seen_module[module] = true;
    for (uint16_t i = 0; i < program->file_count; i++) {
        const VFile *file = &program->files[i];
        if (file->module != module) continue;
        for (size_t j = 0; j < file->import_count; j++) {
            uint16_t dependency = file->imports[j].module;
            if (dependency != V_MATH_MODULE) order_module_init(program, dependency, startup);
        }
    }
    startup->modules[startup->module_count++] = module;
}

/* The initializer may read a constant through several function calls.
 * Walk those direct calls before running the initializer itself. */
static void emit_constant_init(VParser *p, uint32_t core_id, VStartup *startup) {
    if (startup->seen_core[core_id]) return;
    startup->seen_core[core_id] = true;
    const IPCore *core = &g_cf.cores[core_id];
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *node = &g_cf.nodes[i];
        if (node->op == OP_CORE_CALL) emit_constant_init(p, (uint32_t)node->imm, startup);
    }
    VType type = startup->constant_getter[core_id];
    if (type) call(p, OP_CORE_CALL, core_id, type, NULL, 0, 0);
}

static bool module_initializer(const VFunction *function) {
    return !function->receiver && !function->owner.len && !function->param_count &&
           function->result == VT_VOID && cf_str_eq(function->name, CF_STR_LIT("init"));
}

static void prepare_program_init(VParser *p) {
    bool needed = false;
    for (uint32_t i = 0; !needed && i < g_cf.core_count; i++)
        needed = module_initializer(&functions[i]);
    for (size_t i = 0; !needed && i < constants.count; i++)
        needed = runtime_constant(&constants.data[i]);
    for (size_t i = 0; !needed && i < globals.count; i++)
        needed = globals.data[i].initializer.kind || global_initializer_body(&globals.data[i]);
    if (!needed || (!has_runtime() && !p->tests)) return;
    if (g_cf.core_count == MAX_CORES) cf_die(0, "V: too many functions for module initialization");
    p->startup_core = (int)g_cf.core_count++;
    functions[p->startup_core] = (VFunction){0};
    IPCore *core = &g_cf.cores[p->startup_core];
    cf_reset_core(core);
    strcpy(core->name, ".Lcf_v_startup");
    core->is_static = true;
    core->ret_type = abi_type(VT_VOID);
}

static void lower_program_init(VParser *p) {
    if (p->startup_core < 0) return;
    p->core = &g_cf.cores[p->startup_core];
    p->core->start_node = g_cf.node_count;
    begin_array_scope(p);
    VStartup startup = {0};
    order_module_init(p->program, 0, &startup);
    for (size_t i = 0; i < constants.count; i++) {
        const VConstant *value = &constants.data[i];
        if (runtime_constant(value)) startup.constant_getter[value->getter] = value->type;
    }
    for (uint16_t i = 0; i < startup.module_count; i++) {
        uint16_t module = startup.modules[i];
        /* Constant expressions can read the default fields of a global
         * record. Initialize its storage before running constant getters. */
        for (size_t j = 0; j < globals.count; j++) {
            const VGlobal *global = &globals.data[j];
            if (global->module == module && global->initialize_default)
                call(p, OP_CORE_CALL, global->initializer_id, VT_VOID, NULL, 0, 0);
        }
        for (size_t j = 0; j < constants.count; j++) {
            const VConstant *value = &constants.data[j];
            if (value->module == module && runtime_constant(value)) emit_constant_init(p, value->getter, &startup);
        }
        for (size_t j = 0; j < globals.count; j++) {
            const VGlobal *global = &globals.data[j];
            if (global->module != module || (!global->initializer.kind && !global->expression.token.kind)) continue;
            p->file = global->file;
            g_cf.diagnostic_file = p->program->files[p->file].path;
            if (global->initializer.kind) {
                p->lex.token = global->initializer;
                VType result = functions[global->initializer_id].result;
                VValue value = invoke(p, OP_CORE_CALL, global->initializer_id, result, NULL, 0);
                store_global_initializer(p, global, value);
            } else {
                call(p, OP_CORE_CALL, global->initializer_id, VT_VOID, NULL, 0, 0);
            }
        }
        int initializer = find_function(p, module, CF_STR_LIT("init"), VT_VOID);
        if (initializer >= 0 && module_initializer(&functions[initializer]))
            call(p, OP_CORE_CALL, initializer, VT_VOID, NULL, 0, 0);
    }
    end_array_scope(p);
    emit(p, OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
}

static void lower_function(VParser *p, uint32_t id) {
    narrowing.count = 0;
    p->core = &g_cf.cores[id];
    p->core->start_node = g_cf.node_count;
    VFunction function = functions[id];
    p->share_panics = true;
    p->comptime_field = function.comptime_captures;
    p->panic_count = 0;
    p->lex = function.body;
    p->file = function.file;
    if (CF_DEBUG) cf_debug_location(p->program->files[p->file].path, p->lex.token.line);
    p->bindings = function.bindings;
    p->result_type = function.result;
    bool previous_unsafe = p->unsafe;
    p->unsafe = function.unsafe_call || p->program->files[function.file].translated;
    p->direct_array_access = function.direct_array_access;
    p->noreturn = function.noreturn && !function.inactive;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    p->local = -1;
    p->defer_count = p->function_defer_count = p->root_defer_count = p->label_count = p->return_count = 0;
    p->reuse_slot = p->reuse_end = 0;
    p->function_defer_base = p->return_slot = WIRE_NONE;
    p->exit_label = UINT32_MAX;
    p->exit_slot = p->array_owner_slot = WIRE_NONE;
    unsigned function_defers = function.inactive ? 0 : inspect_function_body(current_module(p), p->lex, function.expression_end);
    uint8_t hidden = indirect_result(function.result);
    if (hidden) slot(p);
    for (uint8_t i = 0; i < function.param_count; i++) {
        uint16_t index = i + hidden;
        CfStr name = g_cf.body_params[p->core->body_param_offset + index].name;
        VType type = function.params[i];
        bool mutable = parameter_bit(function.mutable_params, i);
        /* Mutable scalars arrive by address, even for floating-point T. */
        VType storage = mutable && uses_mutable_cell(type) ? VT_POINTER : type;
        uint16_t slot = add_local(p, (VToken){name, V_NAME, line(p)}, storage, mutable);
        p->locals[slot].type = type;
        p->locals[slot].mutable_parameter = mutable;
    }
    if (vlib_string_receiver(function.receiver, current_module(p))) {
        uint16_t length = slot(p);
        write_slot(p, length, normalize_register(p, read_slot(p, VT_INT, length)));
        p->locals[hidden].string_size = length + 1;
        if (underlying(function.result) == VT_STRING) slot(p);
    } else if (function.sized_params) {
        for (uint8_t i = 0; i < function.param_count; i++) {
            if (!sized_parameter(&function, i)) continue;
            uint16_t length = slot(p);
            write_slot(p, length, normalize_register(p, read_slot(p, VT_INT, length)));
            p->locals[hidden + i].string_size = length + 1;
        }
        if (underlying(function.result) == VT_STRING) slot(p);
    }
    if (owns_array_result(function.result)) p->array_owner_slot = typed_slot(p, VT_POINTER);
    bind_closure_captures(p, &function);
    begin_array_scope(p);
    for (uint8_t i = 0; i < function.param_count; i++) {
        VType type = function.params[i];
        uint16_t index = i + hidden;
        CfStr name = g_cf.body_params[p->core->body_param_offset + index].name;
        if (cf_str_eq(name, CF_STR_LIT("_"))) continue;
        bool mutable = parameter_bit(function.mutable_params, i);
        bool borrowed = mutable || (!i && function.borrow_receiver);
        VLocal *local = &p->locals[index];
        local->shared = parameter_bit(function.shared_params, i);
        local->reference_parameter = parameter_bit(function.reference_params, i) ||
                                     (alias_type(type) && record_type(single_pointer_target(type)));
        VType base = underlying(type);
        if (mutable && uses_mutable_cell(type)) {
            local->element_ref = true;
            continue;
        }
        VValue value = read_slot(p, type, index);
        if (callback_type(type) && !p->core->is_static) (void)foreign_callback_value(p, value);
        if (base == VT_INT || base == VT_I32 || base == VT_BOOL || narrow_integer(base) || unsigned_word(base)) {
            if (base == VT_INT && p->core->py_export) value.wire = op(p, OP_SXTW, value.wire, WIRE_NONE);
            else value = normalize_register(p, value);
            write_slot(p, index, value);
        }
        if (record_type(type)) {
            VAddressedName *addressed = addressed_name(name);
            bool retain = !borrowed && retain_local_record(type, addressed);
            if (map_type(type) && has_runtime() && array_escapes(name)) {
                /* The closure and the caller must observe the same entries.
                 * Promote the caller's headers before snapshotting the parameter. */
                VValue owner = application_allocations(p, line(p));
                copy_record(p, value, copy_array_value(p, value, owner, V_RECORD_SHARE));
            }
            if (!borrowed) {
                value = retain ? retain_record_storage(p, value, line(p)) : snapshot_record(p, value);
                write_slot(p, index, value);
            }
            local->addressable_record = borrowed || retain;
            local->borrowed_record = borrowed;
            local->stable_record = retain || local->shared || (borrowed && record_of(type)->heap);
        } else if (array_type(type)) {
            local->borrowed_array = borrowed;
            local->array_parameter = true;
        } else if (base == VT_STRING) {
            init_string_local(p, index, value);
            if (!mutable && (function.direct_array_access || function.sized_params)) {
                /* Indexed reads still check string bounds. Resolve an
                 * unknown length once instead of rescanning on each byte. */
                VValue text = local_value(p, index);
                VValue length = collection_length(p, text, line(p));
                if (!local->string_size) local->string_size = typed_slot(p, VT_INT) + 1;
                write_slot(p, local->string_size - 1, length);
            }
        } else if (uses_mutable_cell(type)) {
            VAddressedName *addressed = addressed_name(name);
            if (addressed) init_scalar_local(p, index, value, addressed->explicit_address);
        }
    }
    if (function_defers) {
        if (function_defers > V_MAX_DEPTH) cf_die(line(p), "V: too many defer(fn) blocks");
        p->return_label = label(p);
        p->resume_slot = slot(p);
        if (p->core->ret_type.base != VT_VOID) p->return_slot = typed_slot(p, p->core->ret_type.base);
        p->function_defer_base = p->core->num_locals;
        VValue zero = constant(p, VT_INT, 0);
        for (unsigned i = 0; i < function_defers; i++) write_slot(p, slot(p), zero);
    }
    if ((int32_t)id == g_cf.main_core_id && p->startup_core >= 0)
        call(p, OP_CORE_CALL, p->startup_core, VT_VOID, NULL, 0, 0);
    if (function.expression_end) {
        bool terminated = function.result == VT_VOID && statement(p);
        if (!terminated) return_statement(p, line(p));
        if (token(p).text.ptr != function.expression_end) cf_die(line(p), "V: unexpected token in lambda body");
    } else if (function.inactive || !block(p, NULL)) {
        if (p->noreturn)
            cf_die(function.body.token.line, "V: @[noreturn] function '%.*s' can reach the end",
                   CF_STR_FMT(function.name));
        bool void_result = result_type(p->result_type) && result_payload_type(p->result_type) == VT_VOID;
        if (p->result_type != VT_VOID && !void_result && !void_option(p->result_type) && (int32_t)id != g_cf.main_core_id)
            cf_die(function.body.token.line, "V: function '%.*s' can reach the end without returning a value",
                   CF_STR_FMT(function.name));
        if (void_result) return_result(p, (VValue){.type = VT_VOID, .wire = WIRE_NONE}, line(p));
        else if (void_option(p->result_type)) return_option_status(p, true, line(p));
        else return_statement(p, line(p));
    }
    if (p->function_defer_base != WIRE_NONE) lower_function_defer_exit(p);
    if (p->exit_label != UINT32_MAX) {
        mark(p, p->exit_label);
        retain_returned_array_reference(p, &function);
        end_array_scope(p);
        uint16_t wire = p->exit_slot == WIRE_NONE ? WIRE_NONE : read_slot(p, p->exit_type, p->exit_slot).wire;
        emit(p, OP_RET, flags(p->exit_type), 0, wire, WIRE_NONE, WIRE_NONE, 0);
    }
    p->share_panics = false;
    for (unsigned i = 0; i < p->panic_count; i++) {
        mark(p, p->panic_blocks[i].target);
        failure_exit(p, "V panic: ", literal(p, p->panic_blocks[i].message));
        emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    }
    for (unsigned i = 0; i < p->label_count; i++) {
        VLabel entry = p->labels[i];
        if (!entry.defined) cf_die(entry.name.line, "V: unknown goto label '%.*s'", CF_STR_FMT(entry.name.text));
    }
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
    p->reuse_slot = p->reuse_end = 0;
    p->comptime_field = NULL;
    p->unsafe = previous_unsafe;
    addressed_names.count = 0;
    escaping_arrays.count = 0;
}

static void test_call(VParser *p, int id) {
    const VFunction *function = &functions[id];
    VType type = function->result;
    bool fallible = result_type(type) && result_payload_type(type) == VT_VOID;
    if (function->param_count || (type != VT_VOID && !fallible && !void_option(type)))
        cf_die(function->body.token.line, "V: test function '%s' must have no parameters or return payload",
               g_cf.cores[id].name);
    VValue result = invoke(p, OP_CORE_CALL, id, type, NULL, 0);
    if (void_option(type)) guard_or_panic(p, load_field(p, result, &sum_tag_field).wire, "option not set");
    if (!fallible) return;
    VValue error = load_field(p, result, &result_error_field);
    uint32_t done = label(p);
    branch(p, OP_BRZ, error.wire, done);
    failure_exit(p, "V test failed: ", error_value(p, error, true));
    emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    mark(p, done);
}

static void lower_test_entry(VParser *p, uint32_t id) {
    p->core = &g_cf.cores[id];
    cf_reset_core(p->core);
    strcpy(p->core->name, "main");
    p->core->ret_type = abi_type(VT_INT);
    p->core->start_node = g_cf.node_count;
    if (p->startup_core >= 0) call(p, OP_CORE_CALL, p->startup_core, VT_VOID, NULL, 0, 0);
    int begin = find_function(p, 0, CF_STR_LIT("testsuite_begin"), VT_VOID);
    int end = find_function(p, 0, CF_STR_LIT("testsuite_end"), VT_VOID);
    if (begin >= 0 && function_from_test_file(p, (uint32_t)begin)) test_call(p, begin);
    unsigned tests = 0;
    for (uint32_t i = 0; i < id; i++) {
        if (!function_from_test_file(p, i) || strncmp(g_cf.cores[i].name, "test_", 5)) continue;
        test_call(p, (int)i);
        tests++;
    }
    if (!tests) cf_die(1, "V: test file has no test_ functions");
    if (end >= 0 && function_from_test_file(p, (uint32_t)end)) test_call(p, end);
    VValue status = constant(p, VT_INT, 0);
    emit(p, OP_RET, 0, 0, status.wire, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
}

/* The native loader runs these hooks once per library lifetime. Give each
 * input its own symbols when several V objects share a native link. */
static void library_hook(VParser *p, IPCore *core, bool startup) {
    uint32_t key = cf_str_hash(cf_str_cstr(p->program->files[0].path));
    snprintf(core->name, sizeof(core->name), "__cf_v_%s_%08x", startup ? "init" : "fini", key);
    core->is_static = false;
    core->visibility = VIS_HIDDEN;
    v_add_library_hook(core->name, startup);
}

static void lower_library(VParser *p) {
    if (p->startup_core >= 0) library_hook(p, &g_cf.cores[p->startup_core], true);
    if (p->allocations_offset == UINT32_MAX && p->strings_offset == UINT32_MAX &&
        p->exit_callbacks_offset == UINT32_MAX) return;
    if (g_cf.core_count == MAX_CORES) cf_die(0, "V: too many functions for library cleanup");
    p->core = &g_cf.cores[g_cf.core_count++];
    cf_reset_core(p->core);
    library_hook(p, p->core, false);
    p->core->ret_type = abi_type(VT_VOID);
    p->core->start_node = g_cf.node_count;
    run_exit_callbacks(p);
    if (p->strings_offset != UINT32_MAX) release_owned_strings(p);
    if (p->allocations_offset != UINT32_MAX) release_allocations(p, application_allocations(p, 0));
    emit(p, OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
}

/* The host passes char **. V arrays instead advance by a whole string
 * descriptor, including the length and the literal marker. */
static void initialize_program_arguments(VParser *p, VValue argc, VValue argv) {
    VValue args = program_arguments(p);
    VValue bytes = {.type = VT_USIZE, .wire = op(p, OP_MUL, argc.wire, word_constant(p, element_stride(VT_STRING)))};
    VValue data = allocate_application(p, bytes, 8, "program arguments", 0);
    init_array(p, args, data.wire, argc);
    uint16_t index = typed_slot(p, VT_INT);
    write_slot(p, index, constant(p, VT_INT, 0));
    uint32_t loop = label(p), done = label(p);
    mark(p, loop);
    VValue i = read_slot(p, VT_INT, index);
    branch(p, OP_BRNZ, compare(p, CC_GE, i, argc).wire, done);
    VValue source = {.type = VT_POINTER, .wire = offset_elements(p, argv.wire, i, VT_POINTER)};
    VValue text = load_field(p, source, &(VField){.type = VT_STRING});
    VValue target = element_address(p, args, i);
    text.string_size = collection_length(p, text, 0).wire + 1;
    store_field(p, target, &(VField){.type = VT_STRING, .sized_string = true}, text);
    write_slot(p, index, int_op(p, OP_ADD, i, constant(p, VT_INT, 1)));
    jump(p, loop);
    mark(p, done);
}

static void wrap_entry(VParser *p) {
    bool arguments = p->arguments_offset != UINT32_MAX;
    bool allocations = p->allocations_offset != UINT32_MAX;
    bool strings = p->strings_offset != UINT32_MAX;
    bool workers = p->workers_offset != UINT32_MAX;
    if (!arguments && !allocations && !strings && !workers && p->exit_callbacks_offset == UINT32_MAX) return;
    if (g_cf.core_count == MAX_CORES) cf_die(0, "V: too many functions for the application entry point");
    int user_main = g_cf.main_core_id;
    IPCore *body = &g_cf.cores[user_main];
    body->is_static = true;
    strcpy(body->name, ".Lcf_v_main");
    g_cf.main_core_id = (int32_t)g_cf.core_count++;
    p->core = &g_cf.cores[g_cf.main_core_id];
    cf_reset_core(p->core);
    strcpy(p->core->name, "main");
    p->core->ret_type = abi_type(VT_INT);
    p->core->start_node = g_cf.node_count;
    if (arguments) {
        p->core->num_params = 2;
        p->core->param_offset = cf_reserve_param_types(2);
        g_cf.param_types[p->core->param_offset] = abi_type(VT_INT);
        g_cf.param_types[p->core->param_offset + 1] = (CType){.base = TY_I8, .ptr_depth = 2};
        slot(p);
        typed_slot(p, VT_POINTER);
        VValue argc = normalize_register(p, read_slot(p, VT_INT, 0));
        VValue argv = read_slot(p, VT_POINTER, 1);
        initialize_program_arguments(p, argc, argv);
        allocations = true;
    }
    VValue result = call(p, OP_CORE_CALL, user_main, VT_INT, NULL, 0, 0);
    run_exit_callbacks(p);
    uint32_t done = workers ? label(p) : 0;
    if (workers) {
        /* A detached worker may still be using application-owned storage. */
        uint16_t active = emit(p, OP_ATOMIC_LD, 0, MEM_U32, active_workers(p).wire,
                               WIRE_NONE, WIRE_NONE, ATOMIC_ACQUIRE);
        branch(p, OP_BRNZ, active, done);
    }
    if (strings) release_owned_strings(p);
    if (allocations) release_allocations(p, application_allocations(p, 0));
    if (workers) mark(p, done);
    emit(p, OP_RET, 0, 0, result.wire, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
}

static void register_builtin_array(void) {
    VRecord *record = add_record(0);
    *record = (VRecord){.name = "array", .type = VT_ARRAY_VIEW, .module = V_BUILTIN_NAMESPACE,
                        .public = true, .laid_out = true, .has_array = true,
                        .size = V_ARRAY_HEADER, .alignment = 8};
    add_field(record, (VField){.name = CF_STR_LIT("data"), .type = VT_POINTER, .public = true}, 0);
    add_field(record, (VField){.name = CF_STR_LIT("len"), .type = VT_INT, .public = true,
                               .offset = V_ARRAY_LENGTH}, 0);
    add_field(record, (VField){.name = CF_STR_LIT("cap"), .type = VT_INT, .public = true,
                               .offset = V_ARRAY_CAPACITY}, 0);
    add_field(record, (VField){.name = CF_STR_LIT("flags"), .type = array_flags_type, .public = true,
                               .offset = V_ARRAY_FLAGS}, 0);
    add_field(record, (VField){.name = CF_STR_LIT("offset"), .type = VT_INT, .public = true,
                               .offset = V_ARRAY_OFFSET}, 0);
    add_field(record, (VField){.name = CF_STR_LIT("element_size"), .type = VT_INT, .public = true,
                               .offset = V_ARRAY_ELEMENT_SIZE}, 0);
}

#include "native_batches.inc"
#include "reachable.inc"

void v_compile_pipeline(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    cf_reset_ir();
    reset_native_batches();
    memset(native_bodies, 0, sizeof(native_bodies));
    memset(function_heads, 0, sizeof(function_heads));
    g_cf.str_used = 0;
    g_cf.diagnostic_file = path;
    if ((g_cf.cli_flags & CLI_VERILOG) || (!cf_target_dos32() &&
        ((g_cf.cli_flags & CLI_BARE_METAL) ||
         (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64 &&
          g_cf.target_arch != ARCH_RV64 && g_cf.target_arch != ARCH_RV32 && g_cf.target_arch != ARCH_WASM))))
        cf_die(0, "V: expected WebAssembly, hosted ARM64, x86-64, RV64, RV32 or i386-dos");

    v_free_program(&program);
    v_reset_header_bridges();
    for (size_t i = 0; i < link_artifacts.count; i++) free(link_artifacts.data[i]);
    link_artifacts.count = 0;
    link_object_count = 0;
    for (size_t i = 0; i < source_cflags.count; i++) free(source_cflags.data[i]);
    source_cflags.count = 0;
    VParser p = {.program = &program, .local = -1, .tests = v_is_test_file(path), .startup_core = -1, .exit_core = -1,
                 .failure_core = -1, .interface_equal_core = -1, .string_alloc_core = -1, .literal_size_core = -1,
                 .arguments_offset = UINT32_MAX, .allocations_offset = UINT32_MAX, .strings_offset = UINT32_MAX,
                 .exit_callbacks_offset = UINT32_MAX, .workers_offset = UINT32_MAX};
    v_load_program(&program, path, source, builtin_c_condition, &p);
    v_check_output(&program, output_path);
    spawn_entries.count = 0;
    record_helpers.count = 0;
    interface_tags.count = error_tags.count = 0;
    bound_header_calls.count = 0;
    for (VType type = VT_RECORD_BASE; type < VT_RECORD_BASE + record_count; type++) {
        free(record_of(type)->fields);
        free(record_of(type)->parents.data);
    }
    record_count = 0;
    c_records.count = 0;
    c_integer_constants.count = 0;
    *add_record(0) = (VRecord){.name = "Error", .type = VT_RECORD_BASE, .module = V_MAX_MODULES,
                              .public = true, .laid_out = true, .size = 1, .alignment = 1};
    named_types.count = 0;
    enum_members.count = 0;
    pending_enums.count = 0;
    register_builtin_enums(&p);
    register_builtin_array();
    *add_record(0) = (VRecord){.name = "i128", .type = VT_I128, .module = V_BUILTIN_NAMESPACE,
                              .public = true, .laid_out = true, .size = 16, .alignment = 16};
    *add_record(0) = (VRecord){.name = "u128", .type = VT_U128, .module = V_BUILTIN_NAMESPACE,
                              .public = true, .laid_out = true, .size = 16, .alignment = 16};
    VRecord *message = add_record(0);
    *message = (VRecord){.name = "MessageError", .type = VT_MESSAGE_ERROR, .module = V_BUILTIN_NAMESPACE,
                         .public = true, .laid_out = true, .size = 16, .alignment = 8};
    add_field(message, (VField){.name = CF_STR_LIT("msg"), .type = VT_STRING, .public = true}, 0);
    add_field(message, (VField){.name = CF_STR_LIT("code"), .type = VT_INT, .public = true, .offset = 8}, 0);
    field_defaults.count = 0;
    field_attributes.count = 0;
    closure_captures.count = 0;
    while (comptime_captures) {
        VComptimeCapture *next = comptime_captures->next;
        free(comptime_captures);
        comptime_captures = next;
    }
    static_locals.count = 0;
    initialized_fields.count = 0;
    literal_fields.count = 0;
    generic_records.count = 0;
    type_bindings.count = 0;
    enum_cases.count = 0;
    constants.count = 0;
    binary_literals.count = 0;
    register_builtin_constants();
    globals.count = 0;
    array_constants.count = 0;
    static_array_items.count = 0;
    array_items.count = 0;
    callbacks.count = 0;
    results.count = threads.count = 0;
    channels.count = 0;
    pointer_types.count = 0;
    generic_functions.count = 0;
    body_ends.count = next_body = 0;
    comptime_functions.count = 0;
    computed_types.count = 0;
    for (size_t i = 0; i < generated_field_names.count; i++) free(generated_field_names.data[i]);
    generated_field_names.count = 0;
    for (size_t i = 0; i < template_sources.count; i++) free(template_sources.data[i]);
    template_sources.count = 0;
    for (size_t i = 0; i < arrays.count; i++) free(arrays.data[i].name);
    arrays.count = 0;
    empty_array_offset = UINT32_MAX;
    empty_string_offset = UINT32_MAX;
    foreign_count = 0;
    foreign_params.count = 0;
    for (int pass = 0; pass < 2; pass++) {
        p.declaring_records = pass == 0;
        for (uint16_t i = 0; i < program.file_count; i++) {
            /* Lazy builtin files contain individually registered declarations,
             * not a top-level declaration stream for the second pass. */
            if (program.files[i].module == V_BUILTIN_NAMESPACE) continue;
            p.file = i;
            p.bridge_context = false;
            p.lex = program.files[i].declarations;
            g_cf.diagnostic_file = program.files[i].path;
            bool entry = i == 0 && !p.tests && (!path || !strcmp(path, program.files[i].path)) &&
                         cf_str_eq(program.modules[0].name, CF_STR_LIT("main"));
            register_declarations(&p, entry);
            expect(&p, 0, "end of source");
        }
        if (p.declaring_records) {
            for (size_t i = 0; i < named_types.count; i++) resolve_enum(&p, (VType)(VT_ALIAS_BASE + i));
            for (size_t i = 0; i < named_types.count; i++) resolve_alias_type(&p, (VType)(VT_ALIAS_BASE + i));
            for (VType type = VT_RECORD_BASE; type < VT_RECORD_BASE + record_count; type++)
                layout_record(&p, record_of(type));
        }
    }
    /* Link workers hand their source inputs to the parent via the manifest. */
    if (cli_input && !cli_object && !cli_worker && link_artifacts.count && !(g_cf.cli_flags & CLI_EMIT_ONLY))
        v_start_link_source_compiles();
    if (link_artifacts.count && !(g_cf.cli_flags & CLI_HOSTED)) g_cf.cli_flags |= CLI_HOSTED_OBJ;
    int64_t parsed = cf_now_ns();
    p.load_builtin_declarations = true;
    size_t declared = record_count;
    for (size_t i = 0; i < declared; i++)
        check_implements(&p, record_of((VType)(VT_RECORD_BASE + i)));
    uint32_t definitions = g_cf.core_count;
    for (size_t i = 0; i < constants.count; i++) resolve_constant(&p, &constants.data[i]);
    prepare_constant_getters(&p);
    prepare_globals(&p);
    prepare_program_init(&p);
    if (p.tests) {
        if (g_cf.main_core_id >= 0) {
            IPCore *main = &g_cf.cores[g_cf.main_core_id];
            strcpy(main->name, ".Lcf_v_test_main");
            main->is_static = true;
            main->ret_type = abi_type(VT_VOID);
        }
        if (g_cf.core_count == MAX_CORES) cf_die(1, "V: too many functions for a test entry point");
        g_cf.main_core_id = (int32_t)g_cf.core_count++;
        functions[g_cf.main_core_id] = (VFunction){0};
    } else if (g_cf.main_core_id < 0 && !(g_cf.cli_flags & CLI_HOSTED_OBJ) && !cf_link_active()) {
        cf_die(1, "V: expected fn main()");
    }
    lower_reachable_bodies(&p, definitions);
    p.bindings = 0;
    lower_program_init(&p);
    if (p.tests) lower_test_entry(&p, (uint32_t)g_cf.main_core_id);
    lower_program_failure(&p);
    lower_program_exit(&p);
    if (g_cf.main_core_id >= 0) wrap_entry(&p);
    else if (g_cf.cli_flags & CLI_SHARED) lower_library(&p);
    v_check_output(&program, output_path);
    collect_c_header_bridges(&program);
    v_group_header_bridges(&program);
    if (v_header_bridge_units() && !(g_cf.cli_flags & CLI_HOSTED)) g_cf.cli_flags |= CLI_HOSTED_OBJ;
    cf_pkg_config_free(p.packages);
    if (native_batches.count) {
        save_native_batch(&p, true);
        cf_codegen_object_batches(start, parsed, cf_now_ns(), load_native_batch, NULL);
        reset_native_batches();
    } else {
        cf_codegen(start, parsed, cf_now_ns());
    }
    g_cf.diagnostic_file = NULL;
    v_free_program(&program);
}
