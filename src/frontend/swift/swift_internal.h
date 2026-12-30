/* Shared definitions for the split direct-IR Swift frontend. */
#ifndef CF_SWIFT_INTERNAL_H
#define CF_SWIFT_INTERNAL_H

#include "frontend/frontend.h"
#include "cfabric_ir.h"
#include "ir/rt_caps.h"
#include "cf_str.h"
#include "frontend/diag.h"
#include "swift_diag.h"
#include "swift_limits.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


typedef enum { SW_EOF, SW_ID, SW_INT, SW_UINT, SW_DOUBLE, SW_STATIC_STRINGS, SW_STATIC_INIT, SW_FIELD_INIT, SW_UUID_DEFAULT, SW_STRUCT_DEFAULT, SW_ACTOR_DEFAULT, SW_ENUM_DEFAULT, SW_ENUM_SCALAR_DEFAULT, SW_ENUM_LITERAL_DEFAULT, SW_STR, SW_SYM, SW_REGEX } SwKind;


typedef struct {
    SwKind kind;
    char text[96];
    long long value;      /* integer value, or the character count for SW_STR */
    int interp;           /* SW_STR: chunk ends with '\(' / literal has '\(...)' */
    int closing;          /* first closing triple quote, zero for single-line strings */
    int hashes;          /* extended string delimiter length */
    int raw_pos;          /* SW_STR or SW_REGEX: source index of first content char */
    int line;
} SwToken;

typedef struct {
    int owner, type;
    char name[48];
    SwToken literal;
    unsigned init_core;
    int deferred_array;
    char inferred_member[48];
    char map_source[48];
    int task_local, main_actor, stored_closure, factory, mutable_storage, private_set;
    uint32_t offset;
} SwStaticLet;


typedef struct {
    int start, end, next_line;
} SwSkip;

typedef struct {
    const SwSkip *skips;
    int nskips;
    int *string_limit;
    int *uses_uniqueness;
    int directive;
    const char *src;
    int pos, line;
    SwToken t;
} SwLexer;


typedef struct {
    int pos, line;
    SwToken t;
} SwSave;


typedef enum {
    SW_T_INT, SW_T_BOOL, SW_T_ENUM, SW_T_OPTIONAL, SW_T_STRUCT, SW_T_CLASS,
    SW_T_PROTOCOL, SW_T_ACTOR, SW_T_ARRAY, SW_T_RANGE, SW_T_TEXT_RANGE, SW_T_REVERSED_RANGE, SW_T_STRIDE, SW_T_STRING_INDEX, SW_T_STRING_INDICES, SW_T_SUBSTRING,
    SW_T_SCALAR, SW_T_SCALAR_VIEW, SW_T_SCALAR_ARRAY, SW_T_SCALAR_SLICE, SW_T_VALUE_SLICE,
    SW_T_STRING, SW_T_CHARACTER, SW_T_REGEX,
    SW_T_METATYPE, SW_T_KEY_PATH, SW_T_PARAM_LIST, SW_T_APPLICATION, SW_T_PARAM, SW_T_ASSOC, SW_T_ASSOC_PARAM, SW_T_LOCK, SW_T_UINT8, SW_T_UINT16, SW_T_INT32, SW_T_INT64, SW_T_UINT32, SW_T_UINT64, SW_T_UUID, SW_T_DATE, SW_T_DATE_INTERVAL, SW_T_ISO_STYLE, SW_T_ISO_OPTIONS, SW_T_DATE_FORMATTER, SW_T_CALENDAR, SW_T_TIME_ZONE, SW_T_LOCALE, SW_T_URL, SW_T_URL_COMPONENTS, SW_T_URL_REQUEST, SW_T_URL_RESPONSE, SW_T_HTTP_RESPONSE, SW_T_URL_ERROR, SW_T_NS_ERROR, SW_T_URL_ERROR_CODE, SW_T_URL_SESSION, SW_T_SESSION_CONFIGURATION, SW_T_URL_PROTOCOL_CLASS, SW_T_SESSION_BYTES, SW_T_NATIVE_DELEGATE, SW_T_URL_CHALLENGE, SW_T_URL_CREDENTIAL, SW_T_URL_TASK, SW_T_URL_DATA_TASK, SW_T_RAW_POINTER, SW_T_RAW_BUFFER, SW_T_C_POINTER, SW_T_C_CHAR, SW_T_FS_PATH, SW_T_C_CALLBACK, SW_T_OPAQUE_POINTER, SW_T_UNMANAGED, SW_T_TIMER, SW_T_DISPATCH_TIME, SW_T_WORK_ITEM, SW_T_QUEUE, SW_T_DIRECTORY_ENUMERATOR, SW_T_FILE_ATTRIBUTES, SW_T_ATTRIBUTE_NUMBER, SW_T_NS_REGEX, SW_T_MUTABLE_STRING, SW_T_PROCESS, SW_T_PIPE, SW_T_INPUT_STREAM, SW_T_FILE_HANDLE, SW_T_UTF8, SW_T_DICT, SW_T_VALUES, SW_T_KEYS, SW_T_ENUMERATED,
    SW_T_STREAM, SW_T_STREAM_WRITER, SW_T_STREAM_ITERATOR,
    SW_T_REVERSED_ARRAY, SW_T_LAZY_COMPACT, SW_T_CHARACTER_SET, SW_T_COCOA_ERROR, SW_T_COCOA_CODE, SW_T_CAUGHT_ERROR, SW_T_CONTINUATION, SW_T_TASK, SW_T_TASK_GROUP, SW_T_UNIT, SW_T_CLOCK, SW_T_INSTANT, SW_T_DURATION, SW_T_EFFECT_RESULT, SW_T_JSON_ENCODER, SW_T_JSON_DECODER, SW_T_ENCODER, SW_T_SINGLE_ENCODING, SW_T_DECODER, SW_T_SINGLE_DECODING, SW_T_UNKEYED_DECODING, SW_T_KEYED_DECODING, SW_T_USER_INFO_KEY, SW_T_ATTRIBUTE_KEY, SW_T_ATTRIBUTED_STRING, SW_T_DATA, SW_T_NSSTRING, SW_T_VALUE_ARRAY, SW_T_SET, SW_T_CALLBACK, SW_T_MAIN_CALLBACK, SW_T_INOUT_CALLBACK, SW_T_DOUBLE, SW_T_FLOAT,
    SW_T_ANY, SW_T_OBJECT_ID, SW_T_SELECTOR, SW_T_HASHER, SW_T_NSNULL, SW_T_OBJC_BOOL, SW_T_NS_APPLICATION, SW_T_PASTEBOARD_TYPE, SW_T_NS_PASTEBOARD, SW_T_NS_DRAG_INFO, SW_T_NS_CURSOR, SW_T_NS_OBJECT_PROTOCOL, SW_T_NS_EVENT, SW_T_NS_WINDOW, SW_T_NS_SCREEN, SW_T_NS_CONTEXT, SW_T_CG_CONTEXT, SW_T_NS_PATH, SW_T_NS_IMAGE, SW_T_NS_RESPONDER, SW_T_NS_ALERT, SW_T_NS_MENU_ITEM, SW_T_NS_CODER, SW_T_CA_LAYER, SW_T_NS_VIEW, SW_T_LOGGER, SW_T_HASH_TABLE, SW_T_MAP_TABLE, SW_T_MTK_LOADER, SW_T_MTL_BUFFER, SW_T_MTL_DEVICE, SW_T_MTL_TEXTURE, SW_T_MTL_DESCRIPTOR, SW_T_CV_DISPLAY_LINK, SW_T_CF_ARRAY, SW_T_NS_COLOR, SW_T_NS_FONT, SW_T_UT_TYPE, SW_T_USER_DEFAULTS, SW_T_FILE_MANAGER, SW_T_NOTIFICATION_CENTER, SW_T_NOTIFICATION_CONTENT, SW_T_NOTIFICATION_TRIGGER, SW_T_DATE_COMPONENTS, SW_T_NOTIFICATION_SETTINGS
} SwTKind;

static inline int sw_objc_kind(SwTKind kind) {
    if (kind == SW_T_URL_REQUEST || kind == SW_T_URL_RESPONSE || kind == SW_T_HTTP_RESPONSE)
        return cf_target_darwin() && !(g_cf.cli_flags & CLI_VERILOG);
    return kind == SW_T_NS_DRAG_INFO || kind == SW_T_NS_PASTEBOARD || kind == SW_T_NS_CURSOR || kind == SW_T_NS_OBJECT_PROTOCOL || kind == SW_T_NS_EVENT || kind == SW_T_NS_PATH || kind == SW_T_NS_CONTEXT || kind == SW_T_CG_CONTEXT || kind == SW_T_NS_IMAGE || kind == SW_T_NS_RESPONDER || kind == SW_T_NS_SCREEN || kind == SW_T_NS_WINDOW || kind == SW_T_NS_ALERT || kind == SW_T_NS_MENU_ITEM || kind == SW_T_CA_LAYER || kind == SW_T_NS_CODER || kind == SW_T_NS_VIEW || kind == SW_T_ATTRIBUTED_STRING || kind == SW_T_HASH_TABLE || kind == SW_T_MAP_TABLE || kind == SW_T_LOGGER || kind == SW_T_MTK_LOADER || kind == SW_T_MTL_BUFFER || kind == SW_T_MTL_DEVICE || kind == SW_T_MTL_TEXTURE || kind == SW_T_MTL_DESCRIPTOR ||
           kind == SW_T_CF_ARRAY || kind == SW_T_CV_DISPLAY_LINK || kind == SW_T_NS_COLOR || kind == SW_T_NS_FONT || kind == SW_T_NOTIFICATION_TRIGGER || kind == SW_T_DATE_COMPONENTS || kind == SW_T_NOTIFICATION_CONTENT || kind == SW_T_NOTIFICATION_SETTINGS || kind == SW_T_LOCALE || kind == SW_T_TIME_ZONE || kind == SW_T_DATE_FORMATTER || kind == SW_T_CALENDAR || kind == SW_T_NS_REGEX || kind == SW_T_DIRECTORY_ENUMERATOR || kind == SW_T_FILE_ATTRIBUTES || kind == SW_T_MUTABLE_STRING || kind == SW_T_URL_COMPONENTS || kind == SW_T_URL_TASK || kind == SW_T_URL_DATA_TASK ||
           kind == SW_T_URL_SESSION || kind == SW_T_SESSION_CONFIGURATION ||
           kind == SW_T_NATIVE_DELEGATE || kind == SW_T_URL_CHALLENGE || kind == SW_T_URL_CREDENTIAL ||
           kind == SW_T_TIMER || kind == SW_T_WORK_ITEM || kind == SW_T_QUEUE || kind == SW_T_PROCESS || kind == SW_T_PIPE ||
           kind == SW_T_INPUT_STREAM || kind == SW_T_FILE_HANDLE;
}


enum { SW_TYPE_INT = SW_SWIFT_TYPE_INT, SW_TYPE_BOOL = SW_SWIFT_TYPE_BOOL,
       SW_TYPE_STRING = SW_SWIFT_TYPE_STRING, SW_TYPE_DOUBLE = 3, SW_TYPE_FLOAT = 4 };


typedef struct {
    SwTKind kind;
    int ref;       /* enum or struct id */
    int inner;     /* optional's inner type */
} SwType;


typedef struct {
    char name[48];
    int type;
    int is_let;
    int private_set, setter_file, is_weak, unsafe_unowned, nonisolated;
} SwField;


typedef struct {
    char name[SW_FUNCTION_NAME_SIZE];
    int static_owner;
    int error_type; /* one-based explicit thrown type */
    int rethrows_param; /* one-based index of the throwing callback */
    int ntypes;
    char tnames[SW_MAX_GEN_PARAMS][48];
    int nparams;
    char pnames[16][48];
    int ptypes[16];
    int ret_type;
    int has_result;
    unsigned inout_mask;
    int body_pos;
    int body_line;
    SwToken body_tok;
    int line;
    /* S8b: 0 free function, 1 struct method, 2 enum method, 3 class method. */
    int owner_kind;
    int is_convenience;
    int owner_index;
    int method_index;
    int is_mutating;
    unsigned nil_defaults, escaping_mask;
    char param_labels[16][48];
    /* S8d: protocol constraints per type parameter. */
    int nconstraints[SW_MAX_GEN_PARAMS];
    int constraints[SW_MAX_GEN_PARAMS][SW_MAX_CONSTRAINTS];
    /* S11b: where equality constraints (T.Assoc == U or T == U). */
    int neq;
    int eq_lhs[SW_MAX_GEN_EQS];
    int eq_rhs[SW_MAX_GEN_EQS];
} SwGeneric;

enum { SW_GENERIC_ACTOR = 7 };


typedef struct {
    char name[SW_FUNCTION_NAME_SIZE];
    unsigned core;
    int is_extern;
    int is_getter, is_setter, main_actor, nonisolated, variadic, unavailable;
    unsigned setter_core;
    int private_set, setter_file;
    int isolated_owner;
    int isolated_param, isolated_message; /* one-based receiver and dispatcher IDs */
    unsigned default_mask, escaping_mask;
    unsigned enum_literal_mask;
    int64_t default_int[16];
    int nparams;
    char pnames[16][48];
    int ptypes[16];
    int ret_type;
    int flat_arity;
    int is_mutating, is_consuming, error_type, overloaded, is_convenience, is_failable;
    int has_default, extension_only;
    /* S13b: generic protocol requirement/default without its own core until
     * instantiated, plus the generic default template index when present. */
    int default_gen_index;
    /* S8b: generic method template flag and index into p->generics. */
    int is_generic;
    int gen_index;
    int has_result;
    int is_emitted;         /* S8c: generic-type instance method emitted */
    /* Bit i is set when parameter i is an inout borrow. */
    unsigned inout_mask;
    /* Actor methods keep the lexer position of their body `{` so the
     * dispatcher can replay the body once per actor instance. */
    int body_pos;
    int body_line;
    SwToken body_tok;
} SwFunc;


typedef struct {
    char name[48];
    int line, optionals, array, dict_key, application_pos;
} SwDeferredType;

typedef struct {
    char name[48];
    int ftype;
    int is_let, private_set, setter_file;
    int default_kind;
    long long default_value;
    SwDeferredType deferred;
    SwSave application;
} SwGenField;


typedef struct {
    char name[48];
    long long value;
    int nfields;
    char field_names[SW_MAX_FIELDS][32];
    int field_types[SW_MAX_FIELDS];
} SwGenCase;


typedef struct {
    char name[48];
    int nparams;
    char pnames[16][48];
    int ptypes[16];
    int ret_type;
    int is_mutating;
    int body_pos;
    int body_line;
    SwToken body_tok;
    int line;
    /* S11b: generic methods inside generic types replay their header once
     * the enclosing type's arguments are known. S13a: generic initializers
     * also keep a template generic entry indexed by gen_index, with nouter
     * enclosing-type parameters seeded before the initializer's own. */
    int pending_signature;
    int is_generic;
    int gen_index;
    int nouter;
    unsigned default_mask, inout_mask;
    unsigned enum_literal_mask;
    int64_t default_int[16];
    char labels[16][48];
    int is_getter;
    SwGenField result_field;
    int extension_param; /* one-based index, zero for an ordinary method */
    int extension_type, extension_protocol;
    int has_result;
    int sig_pos;
    int sig_line;
    SwToken sig_tok;
} SwGenMethod;


typedef struct {
    char name[48];
    int outer_scope;
    int kind;               /* 1 struct, 2 enum, 3 class */
    int ntypes;
    char tnames[SW_MAX_GEN_PARAMS][48];
    int nproto;
    int protos[SW_MAX_PROTOCOLS];
    int line;
    int nfields;            /* struct/class */
    SwGenField fields[SW_MAX_FIELDS];
    int has_init;           /* class */
    SwGenMethod init;
    SwSave struct_inits[SW_MAX_STRUCT_METHODS];
    int nstruct_inits;
    SwSave deinit_body;
    int nmethods;
    SwGenMethod methods[SW_MAX_STRUCT_METHODS];
    int ncases;             /* enum */
    SwGenCase cases[SW_MAX_ENUM_CASES];
    int nconstraints[SW_MAX_GEN_PARAMS];
    int constraints[SW_MAX_GEN_PARAMS][SW_MAX_CONSTRAINTS];
    int neq;
    int eq_lhs[SW_MAX_GEN_EQS];
    int eq_rhs[SW_MAX_GEN_EQS];
    int naliases;
    char alias_names[SW_MAX_TYPEALIASES][48];
    int alias_types[SW_MAX_TYPEALIASES];
    SwSave alias_rhs[SW_MAX_TYPEALIASES];
} SwGenericType;

typedef struct SwInitializer {
    struct SwInitializer *next, *delegate;
    unsigned core;
    SwSave signature, body;
    int nparams, flat;
    uint64_t indirect;
    int throwing, failable, error_type, main_actor, in_extension;
    char labels[SW_MAX_STRUCT_FIELDS][48];
    char names[SW_MAX_STRUCT_FIELDS][48];
    int types[SW_MAX_STRUCT_FIELDS];
    SwToken defaults[SW_MAX_STRUCT_FIELDS];
} SwInitializer;


typedef struct {
    char name[48];
    char display_name[64];
    int type_id;
    int nfields;
    int is_tuple;
    char dynamic_base[48];
    int dynamic_root;
    int equatable, codable, decodable, decl_line;
    int hashable, option_set;
    SwInitializer *raw_init;
    SwFunc *description_getter;
    int description_field; /* one-based index of stored description */
    unsigned equality_core, less_core, array_equality_core, array_pattern_core;
    SwInitializer *integer_literal_init;
    int pending_layout, laying_out;
    SwDeferredType deferred[SW_MAX_STRUCT_FIELDS];
    SwInitializer *initializers, *string_literal_init;
    unsigned did_set[SW_MAX_STRUCT_FIELDS];
    int coding_keys, key_index[SW_MAX_STRUCT_FIELDS];
    SwSave encoder_body;
    char encoder_name[48];
    int encode_nil[SW_MAX_STRUCT_FIELDS];
    int encode_count;
    int encode_order[SW_MAX_ENUM_CASES]; /* stored field or -(constant key + 1) */
    int64_t encode_integer[SW_MAX_ENUM_CASES];
    enum { SW_ENCODE_ALWAYS, SW_ENCODE_NONEMPTY, SW_ENCODE_TRUE } encode_if[SW_MAX_STRUCT_FIELDS];
    SwFunc *encode_method[SW_MAX_STRUCT_FIELDS];
    int encode_receiver[SW_MAX_STRUCT_FIELDS];
    SwFunc *encode_getter;
    int encode_single; /* one-based index of single-value payload */
    int encode_guard; /* one-based index of optional required to be nil */
    SwToken defaults[SW_MAX_STRUCT_FIELDS];
    int total_nvals;
    SwSave method_signatures[SW_MAX_STRUCT_METHODS];
    char method_labels[SW_MAX_STRUCT_METHODS][16][48];
    int field_off[SW_MAX_STRUCT_FIELDS];
    SwField fields[SW_MAX_STRUCT_FIELDS];
    int nmethods;
    SwFunc methods[SW_MAX_STRUCT_METHODS];
    int nproto;
    int protos[SW_MAX_PROTOCOLS];
    /* S8c: set when this concrete type was monomorphized from a generic type. */
    int from_generic;
    int gen_tpl;
    int gen_types[SW_MAX_GEN_PARAMS];
    int naliases;
    char alias_names[SW_MAX_TYPEALIASES][48];
    SwDeferredType deferred_aliases[SW_MAX_TYPEALIASES];
    int alias_types[SW_MAX_TYPEALIASES];
    int main_actor;
} SwStruct;


typedef struct {
    char name[48];
    long long value;
    int nfields;
    char field_names[SW_MAX_FIELDS][32];
    int field_types[SW_MAX_FIELDS];
    int field_off[SW_MAX_FIELDS];
    SwDeferredType deferred[SW_MAX_FIELDS];
    int total_nvals;
    char raw[SW_MAX_STRING + 1];
    int raw_len;
    long long raw_bits;
} SwEnumCase;


typedef struct {
    char name[SW_QUALIFIED_NAME_SIZE];
    int type_id;
    int ncases;
    int has_payload;
    int payload_nvals, pending_layout, laying_out;
    unsigned equality_core;
    int string_raw, double_raw, integer_raw, raw_integer_type, case_iterable, coding_key, codable, decodable, equatable, hashable, decl_line;
    int emitting_print, main_actor;
    SwFunc *encoder;
    SwInitializer *initializers;
    SwEnumCase cases[SW_MAX_ENUM_CASES];
    int nmethods;
    int method_pos[SW_MAX_METHODS];
    char method_labels[SW_MAX_METHODS][16][48];
    SwFunc methods[SW_MAX_METHODS];
    int nproto;
    int protos[SW_MAX_PROTOCOLS];
    int from_generic;
    int gen_tpl;
    int gen_types[SW_MAX_GEN_PARAMS];
    int naliases;
    char alias_names[SW_MAX_TYPEALIASES][48];
    int alias_types[SW_MAX_TYPEALIASES];
    int internal_module;
} SwEnum;


typedef struct SwVar SwVar;
typedef struct {
    SwSave body;
    SwVar *locals;
    unsigned count;
    int result;
} SwActorBlock;
typedef struct { SwVar *root; int offset, type, width; } SwBorrow;


typedef struct {
    int type;
    int n;
    uint16_t w[SW_MAX_WIRES];
    /* Unresolved .some(nil)/.some(.none) chains carry depth and base kind
     * until sw_convert knows the target optional type. */
    int some_depth;
    int some_base;
    SwVar *lv_var;          /* originating variable for mutating calls, or NULL */
    int lv_off;             /* flattened slot offset within lv_var */
    int lv_weak;            /* non-owning optional class field */
    int lv_mem;             /* lvalue is indirect class/struct memory */
    uint16_t lv_base;       /* memory lvalue base pointer wire */
    int lv_byte_off;        /* byte offset from lv_base */
    int observer_owner, observer_field;
    unsigned class_observer;
    int literal_range; /* Both bounds can adopt the contains argument type. */
    int try_payload; /* temporary optional produced by try? within a postfix chain */
    int integer_literal; /* 0 for expressions, +1 or -1 for literal sign */
    int shifted_literal; /* a positive literal shifted in an unsigned context */
    int string_literal, scalar_literal, array_literal, float_literal, byte_literals;
    int is_borrow;          /* '&variable' argument: storage is not copied */
} SwVal;


struct SwVar {
    char name[48];
    int type;
    int n;
    int is_var;
    int declaration_loop;
    enum { SW_LOCAL_READY, SW_LOCAL_EMPTY, SW_LOCAL_SET, SW_LOCAL_MAYBE } deferred;
    int is_pending;
    int pending_id;
    SwActorBlock *actor_block;
    SwSave local_function;
    int expanding, is_defer, local_type;
    unsigned capture_offset, capture_base;
    unsigned lazy_site, lazy_ready;
    int owns_refs, actor_field;
    int is_inout;           /* borrowed inout parameter of this core */
    unsigned slots[SW_MAX_WIRES];
};


enum { SW_ENABLED, SW_HIDDEN, SW_FRAME, SW_VIEW_PROPERTY_COUNT };

enum { SW_VIEW_LAYER, SW_VIEW_OPAQUE, SW_VIEW_FLIPPED, SW_VIEW_ACCEPTS, SW_WINDOW_KEY, SW_WINDOW_MAIN, SW_VIEW_THICKNESS, SW_VIEW_DIVIDER_COLOR, SW_WINDOW_CONSTRAIN, SW_VIEW_HIT, SW_VIEW_BACKING, SW_VIEW_SIZE, SW_VIEW_RESIZE_SUBVIEWS, SW_VIEW_LAYOUT, SW_VIEW_DRAW, SW_VIEW_DRAW_DIVIDER, SW_VIEW_CURSOR,
       SW_VIEW_MOVE, SW_VIEW_UNHIDE, SW_VIEW_APPEARANCE, SW_VIEW_WILL_DRAW, SW_VIEW_BECOME, SW_VIEW_RESIGN, SW_VIEW_COMMAND, SW_VIEW_FINDER, SW_VIEW_SELECT_ALL, SW_VIEW_LOAD, SW_VIEW_APPEAR,
        SW_VIEW_KEY_DOWN, SW_VIEW_KEY_UP, SW_VIEW_FLAGS_CHANGED, SW_VIEW_CURSOR_UPDATE, SW_VIEW_MOUSE_DOWN,
        SW_VIEW_MOUSE_UP, SW_VIEW_MOUSE_ENTERED, SW_VIEW_MOUSE_EXITED, SW_VIEW_MOUSE_DRAGGED, SW_VIEW_MOUSE_MOVED,
        SW_VIEW_RIGHT_MOUSE_DOWN, SW_VIEW_RIGHT_MOUSE_UP, SW_VIEW_RIGHT_MOUSE_DRAGGED, SW_VIEW_OTHER_MOUSE_DOWN,
        SW_VIEW_OTHER_MOUSE_UP, SW_VIEW_OTHER_MOUSE_DRAGGED, SW_VIEW_SCROLL_WHEEL, SW_VIEW_PRESSURE_CHANGE,
        SW_VIEW_QUICK_LOOK, SW_VIEW_PERFORM_KEY_EQUIVALENT, SW_VIEW_FIRST_MOUSE, SW_VIEW_MAGNIFY, SW_WINDOW_SEND, SW_WINDOW_RESPONDER, SW_WINDOW_ZOOM, SW_WINDOW_FULLSCREEN,
        SW_VIEW_DRAG_ENTER, SW_VIEW_DRAG_UPDATE, SW_VIEW_DRAG_PREPARE, SW_VIEW_DRAG_PERFORM, SW_VIEW_OVERRIDE_COUNT };

static inline int sw_view_sender_method(int kind) {
    return kind == SW_WINDOW_ZOOM || kind == SW_WINDOW_FULLSCREEN || kind == SW_VIEW_FINDER || kind == SW_VIEW_SELECT_ALL;
}

static inline int sw_view_drag_result(int kind) {
    return kind == SW_VIEW_DRAG_ENTER || kind == SW_VIEW_DRAG_UPDATE;
}

static inline int sw_view_bool_method(int kind) {
    if (kind == SW_WINDOW_RESPONDER || kind == SW_VIEW_DRAG_PREPARE || kind == SW_VIEW_DRAG_PERFORM) return 1;
    return kind == SW_VIEW_BECOME || kind == SW_VIEW_RESIGN || kind == SW_VIEW_PERFORM_KEY_EQUIVALENT || kind == SW_VIEW_FIRST_MOUSE;
}
extern const char *const sw_view_names[SW_VIEW_OVERRIDE_COUNT];

typedef struct {
    char name[48];
    int main_actor, observable, url_protocol, nsobject, nonisolated_deinit;
    uint32_t objc_class_off;
    unsigned url_callbacks, redirect_core, view_dealloc;
    unsigned property_imp[SW_VIEW_PROPERTY_COUNT], property_observer[SW_VIEW_PROPERTY_COUNT];
    int view_base, view_parent, inherited_fields;
    enum { SW_NO_CONTROLLER, SW_WINDOW_CONTROLLER, SW_VIEW_CONTROLLER, SW_NATIVE_WINDOW } appkit_controller;
    int swift_parent, has_children, class_tag, is_final;
    unsigned char method_override[SW_MAX_CLASS_METHODS], method_final[SW_MAX_CLASS_METHODS];
    char view_parent_name[48];
    unsigned view_overrides[SW_VIEW_OVERRIDE_COUNT];
    unsigned objc_actions[SW_MAX_CLASS_METHODS];
    int redirect_method;
    int url_line;
    int type_id;
    int nfields;
    int total_nvals;
    int field_off[SW_MAX_CLASS_FIELDS];
    SwField fields[SW_MAX_CLASS_FIELDS];
    uint64_t default_mask[(SW_MAX_CLASS_FIELDS + 63) / 64];
    unsigned field_core[SW_MAX_CLASS_FIELDS];
    unsigned char lazy_field[SW_MAX_CLASS_FIELDS];
    unsigned did_set[SW_MAX_CLASS_FIELDS];
    int64_t defaults[SW_MAX_CLASS_FIELDS];
    SwSave deferred_fields[SW_MAX_CLASS_FIELDS];
    int has_init;
    unsigned equality_core;
    int implicit_deinit;
    SwFunc deinit;
    char init_labels[16][48];
    SwFunc init;
    int nmethods;
    int method_capacity;
    char (*method_labels)[16][48];
    SwFunc *methods;
    int nproto;
    int protos[SW_MAX_PROTOCOLS];
    int from_generic;
    int gen_tpl;
    int gen_types[SW_MAX_GEN_PARAMS];
    int naliases;
    char alias_names[SW_MAX_TYPEALIASES][48];
    int alias_types[SW_MAX_TYPEALIASES];
    unsigned alias_pos[SW_MAX_TYPEALIASES];
} SwClass;

static inline void sw_default_field(SwClass *cd, int i) {
    cd->default_mask[i / 64] |= UINT64_C(1) << (i % 64);
}

static inline int sw_field_has_default(const SwClass *cd, int i) {
    return (cd->default_mask[i / 64] >> (i % 64)) & 1;
}

static inline uint64_t sw_field_mask(const SwClass *cd, int word) {
    int bits = cd->nfields - word * 64;
    return bits >= 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
}


typedef struct {
    char name[48];
    int type;
    int is_settable, default_nil, nonisolated, extension_only;
    unsigned default_core;
    SwDeferredType deferred;
} SwProtoProp;


typedef struct {
    char name[48];
    int type_id;
    int nmethods;
    SwFunc *methods;
    char (*method_labels)[16][48];
    int signature_end[SW_MAX_PROTO_INSTANCE_METHODS];
    int main_actor, class_only;
    SwInitializer *init_requirements;
    int nstatic_requirements;
    unsigned char static_main_actor[SW_MAX_PROTO_METHODS];
    SwSave static_requirements[SW_MAX_PROTO_METHODS];
    int static_end[SW_MAX_PROTO_METHODS], static_generic[SW_MAX_PROTO_METHODS];
    int static_property[SW_MAX_PROTO_METHODS]; /* one-based resolved type */
    int ngeneric_inits;
    SwSave generic_init_site[SW_MAX_PROTO_METHODS];
    int generic_init_end[SW_MAX_PROTO_METHODS], generic_init[SW_MAX_PROTO_METHODS];
    int unresolved_line, decl_line, resolution, existential_line;
    int parents[SW_MAX_PROTOCOLS], nparents;
    unsigned char inherits[SW_MAX_PROTOCOLS];
    int nprops;
    SwProtoProp props[SW_MAX_PROTO_PROPS];
    int nassocs;
    char assoc_names[SW_MAX_ASSOCS][48];
    int assoc_count[SW_MAX_ASSOCS];
    int assoc_proto[SW_MAX_ASSOCS][SW_MAX_CONSTRAINTS];
    struct {
        char member[48], target[48];
        int type; /* one-based concrete type, or zero for a sibling associated type */
    } projections[SW_MAX_ASSOCS];
    int nself_projections;
    struct { char base[48], member[48]; } self_projections[SW_MAX_ASSOCS];
    int nbindings;
    char binding_names[SW_MAX_TYPEALIASES][48];
    int binding_types[SW_MAX_TYPEALIASES];
} SwProtocol;


typedef struct {
    uint32_t mbox_off;
    unsigned initialized_slot;
    char static_name[48];
    unsigned ready_slot; /* main-side lazy initialization guard */
    int child_id[SW_MAX_ACTOR_FIELDS];
    int default_id[16];
    unsigned supplied_mask;
    unsigned handle_slot;
    SwVar state[SW_MAX_ACTOR_FIELDS];
    uint32_t handler_label;
    uint32_t state_off, call_off;
    unsigned handler_core[SW_MAX_ACTOR_METHODS];
    uint32_t method_labels[SW_MAX_ACTOR_METHODS + 1];
} SwActorInstance;


typedef struct {
    char name[48];
    int type_id;
    int nfields;
    SwField fields[SW_MAX_ACTOR_FIELDS];
    unsigned char has_default[SW_MAX_ACTOR_FIELDS];
    int64_t defaults[SW_MAX_ACTOR_FIELDS];
    SwSave deferred_fields[SW_MAX_ACTOR_FIELDS];
    int has_init;
    SwFunc init;
    SwInitializer *delegating_inits;
    SwSave init_defaults[16];
    char init_labels[16][48];
    SwSave deinit_body;
    unsigned char nonisolated[SW_MAX_ACTOR_FIELDS];
    uint32_t shared_off[SW_MAX_ACTOR_FIELDS];
    int child_line[SW_MAX_ACTOR_FIELDS];
    int nnested;
    SwSave nested[SW_MAX_ACTOR_NESTED];
    int nmethods;
    SwFunc methods[SW_MAX_ACTOR_METHODS];
    char method_labels[SW_MAX_ACTOR_METHODS][16][48];
    /* Each specialized method has its own mailbox ID and type bindings. */
    int template_id[SW_MAX_ACTOR_METHODS]; /* one-based, zero for declarations */
    int bindings[SW_MAX_ACTOR_METHODS][SW_MAX_GEN_PARAMS];
    int ninstances;
    int next_construct;
    int scalar_storage;
    bool active_method[SW_MAX_ACTOR_METHODS];
    unsigned scalar_core[SW_MAX_ACTOR_METHODS];
    SwActorInstance inst[SW_MAX_ACTOR_INSTANCES];
    int naliases;
    char alias_names[SW_MAX_TYPEALIASES][48];
    int alias_types[SW_MAX_TYPEALIASES];
} SwActor;


typedef struct {
    int kind;              /* 0 name, 1 tuple, 2 ignore */
    char name[48];
    int child[SW_MAX_FIELDS];
    int child_count;
    int line;
} SwPatNode;


typedef struct {
    SwPatNode nodes[32];
    int count;
} SwPat;


/* A statement can construct temporaries on only one arm of a branch. */
typedef struct SwCleanup {
    struct SwCleanup *outer;
    IPCore *core;
    unsigned mask, count;
    unsigned slots[32];
    SwClass *classes[32];
    int array_type[32];
    unsigned array_count[32];
} SwCleanup;

typedef struct {
    IPCore *core;
    SwCleanup *cleanup;
    unsigned first, slots[SW_MAX_WIRES];
    uint32_t done;
    int type, hint, returns, compact, pending_nil;
    uint32_t nil_label;
} SwTransformScope;

typedef struct {
    uint16_t base;
    unsigned count, slots[16], offsets[16];
} SwCaptureUpdates;

typedef struct {
    char name[64];
    int result, count, params[16];
} SwCFunction;

typedef struct {
    SwLexer lex;
    IPCore *core;
    SwVar vars[SW_MAX_VARS];
    unsigned var_count;
    SwStaticLet static_lets[SW_MAX_STATIC_LETS];
    int nstatic_lets, static_owner;
    SwVar *initializing_value;
    uint64_t initialized_fields, possible_fields;
    int has_utf8;
    int string_limit;
    int type_scope; /* lexical struct or enum type ID, zero at file scope */
    SwFunc funcs[SW_MAX_FUNCS];
    char extern_names[SW_MAX_FUNCS][96];
    SwSave function_signatures[SW_MAX_FUNCS];
    int function_param_pos[SW_MAX_FUNCS];
    char function_labels[SW_MAX_FUNCS][16][48];
    int function_scopes[SW_MAX_FUNCS];
    unsigned func_count;
    int protocol_static_count;
    struct {
        int protocol, isolated;
        SwSave site;
        char name[48];
    } protocol_statics[SW_MAX_FUNCS];
    unsigned char pending_protocol_static[SW_MAX_FUNCS];
    unsigned empty_callback_core[MAX_CALL_ARGS + 1];
    unsigned method_thunks[MAX_CALL_ARGS], main_thunks[MAX_CALL_ARGS], dispatch_handler;
    struct { SwFunc *target; int callback, line, projection; } callback_defaults[SW_MAX_FUNCS];
    int callback_default_count;
    struct {
        SwSave body;
        int type, owner, count, local_function, main_actor;
        int generic, outer, bindings[SW_MAX_GEN_PARAMS], outer_bindings[SW_MAX_GEN_PARAMS];
        unsigned core;
        struct { char name[48]; int type, mutable, weak, transferred; } captures[16];
    } default_closures[SW_MAX_FUNCS];
    struct { SwSave body; IPCore *core; unsigned scope; } lazy[SW_MAX_FUNCS];
    int lazy_count;
    int default_closure_count, default_closure_emitted;
    SwSave pending_noop[SW_MAX_TYPES];
    unsigned predicate_core[2];
    SwGeneric generics[SW_MAX_GENERICS];
    int generic_count;
    /* S8a: monomorphized generic function instances, memoized by
     * (generic declaration, type argument vector). */
    SwFunc gen_inst[SW_MAX_GEN_INSTANCES];
    int gen_inst_count;
    int gen_inst_generic[SW_MAX_GEN_INSTANCES];
    int gen_inst_emitted[SW_MAX_GEN_INSTANCES];
    int gen_inst_types[SW_MAX_GEN_INSTANCES][SW_MAX_GEN_PARAMS];
    int generic_decl;       /* generic declaration being parsed, or -1 */
    int gen_active_generic; /* generic instance body being emitted, or -1 */
    int gen_active_types[SW_MAX_GEN_PARAMS];
    /* S8c: generic type templates, instances and active type-parameter map. */
    SwSave extensions[SW_MAX_FUNCS];
    int extension_count, array_extension_count, array_struct_count;
    struct { SwSave body; int proto; } array_extensions[SW_MAX_FUNCS];
    int builtin_method_count;
    int builtin_method_owner[SW_MAX_METHODS], builtin_signature_pos[SW_MAX_METHODS];
    int builtin_method_file[SW_MAX_METHODS], builtin_private[SW_MAX_METHODS];
    char builtin_method_labels[SW_MAX_METHODS][16][48];
    SwFunc builtin_methods[SW_MAX_METHODS];
    int string_getter_count;
    SwFunc string_getters[SW_MAX_METHODS];
    int string_getter_file[SW_MAX_METHODS];
    SwSave plain_extensions[SW_MAX_FUNCS];
    int extension_first_method[SW_MAX_FUNCS];
    unsigned char extension_main_actor[SW_MAX_FUNCS];
    int plain_extension_count;
    SwGenericType gen_types[SW_MAX_GEN_TYPES];
    int gen_type_count;
    int generic_type_decl;  /* type template declaration being parsed, or -1 */
    int type_gen_active;    /* type template instance body being emitted, or -1 */
    int type_gen_active_types[SW_MAX_GEN_PARAMS];
    int gen_type_inst_count;
    int gen_type_inst_tpl[SW_MAX_GEN_TYPE_INST];
    int gen_type_inst_nargs[SW_MAX_GEN_TYPE_INST];
    int gen_type_inst_args[SW_MAX_GEN_TYPE_INST][SW_MAX_GEN_PARAMS];
    int gen_type_inst_type[SW_MAX_GEN_TYPE_INST];
    int gen_type_build_count;
    int gen_type_build_tpl[SW_MAX_GEN_TYPE_INST];
    int gen_type_build_nargs[SW_MAX_GEN_TYPE_INST];
    int gen_type_build_args[SW_MAX_GEN_TYPE_INST][SW_MAX_GEN_PARAMS];
    int protocol_decl;      /* protocol declaration being parsed, or -1 */
    unsigned main_core;
    int entry_line;
    char entry_name[SW_FUNCTION_NAME_SIZE];
    int type_count;
    int pending_dict_line[SW_MAX_TYPES];
    unsigned json_core[SW_MAX_TYPES];
    unsigned json_object_core;
    int checking_result, decoding_error, stat_type;
    int resource_key_type;
    int ifaddrs_type, sockaddr_type, sockaddr_in_type, in_addr_type;
    unsigned decoding_error_core, decoding_status;
    unsigned decode_core[SW_MAX_TYPES];
    unsigned array_refs[2][SW_MAX_TYPES];
    unsigned char checking_refs[SW_MAX_TYPES];
    int equality_core[SW_MAX_TYPES]; /* 0 unused, -1 expanding, positive core ID */
    int equality_count, pending_equality[SW_MAX_TYPES];
    SwType types[SW_MAX_TYPES];
    int struct_count;
    SwStruct *structs;
    SwInitializer *initializers;
    int initializer_count;
    int module_alias_count;
    SwLexer module_alias_rhs[SW_MAX_MODULE_ALIASES];
    unsigned char module_alias_bare[SW_MAX_MODULE_ALIASES];
    char module_alias_names[SW_MAX_MODULE_ALIASES][48];
    int module_alias_types[SW_MAX_MODULE_ALIASES];
    int enum_count;
    SwEnum *enums;
    int has_deinit;
    SwCleanup *cleanup;
    unsigned break_vars[SW_MAX_BREAK];
    int class_count;
    int view_headers_scanned, view_header_count;
    struct { char name[48], parent[48]; } view_headers[SW_MAX_CLASSES];
    SwClass *classes;
    int protocol_count, collecting_declarations;
    SwProtocol *protocols;
    int actor_count;
    SwActor *actors;
    int actor_dispatch_core;
    int actor_reply_ready;
    uint32_t actor_reply_off;
    int actor_tid_ready;
    uint32_t actor_tid_off;
    uint32_t actor_loop_label;
    uint32_t actor_done_label;
    int c_constant_count, c_module_count, c_function_count, c_handle_count;
    int c_saw_declaration;
    SwCFunction c_functions[4096];
    char c_handles[512][64];
    struct { char name[64]; int value; } c_constants[SW_MAX_C_CONSTANTS];
    char c_modules[SW_MAX_C_MODULES][64];
    int imports_hitoolbox, imports_os, imports_metal, imports_metalkit, imports_corevideo, imports_quartzcore, imports_coretext, imports_graphics, imports_appkit, imports_uniform_types;
    int imports_dispatch, imports_foundation, imports_darwin;
    int dynamic_lookup;
    int internal_enum_line;
    int final_class, main_actor_class, main_actor_struct, main_actor_enum, main_actor_protocol, in_main_actor, observable_class;
    int imports_security;
    int imports_notifications, imports_observation, imports_power;
    int in_top_level;
    int in_continuation;
    SwTransformScope *in_locked_body;
    int awaiting, try_mode, expression_type;
    int track_uniqueness, weak_captures, readability_used;
    struct SwCatch *handler;
    int *task_failure;
    unsigned task_status;
    unsigned task_key_core, task_key_offset;
    unsigned authorization_core, object_completion_core, directory_error_core, readability_core, data_completion_core;
    struct { IPCore *core; SwCaptureUpdates updates; } directory_handlers[SW_MAX_FUNCS];
    unsigned directory_handler_count;
    int loop_depth;
    int in_actor_method, in_isolated_function, weak_actor_self;
    unsigned redirect_completion;
    int actor_self_id;
    uint64_t pending_shared_fields;
    IPCore *class_init_core;
    unsigned class_init_mask_slot; /* zero outside a managed throwing initializer */
    int in_mutating_method;
    int mut_self_n; /* -1 for a mutable local consuming self without writeback */
    unsigned *actor_ret_slots;
    uint32_t actor_ret_label;
    unsigned actor_scratch_slot;
    IPCore *actor_scratch_core;
    int pending_count;
    int array_site_count;
    int string_site_count;
    unsigned pending_token_slot[SW_MAX_PENDING];
    unsigned pending_ready_slot[SW_MAX_PENDING];
    unsigned pending_result_slot[SW_MAX_PENDING];
    unsigned sig_inout_mask, sig_escaping_mask;
    int sig_has_result, sig_error_type;
    int inout_allowed; /* 1 for functions, 2 for nonmutating value methods */
    /* Write-back slots follow nominal return words, in parameter order. */
    unsigned inout_slots[SW_RETBUF_WORDS];
    int ninout_count;
    int cap_cores[CF_RT_CAP_COUNT];
    uint8_t cap_emitted[CF_RT_CAP_COUNT];
    int arena_ready;
    uint32_t arena_off;
    int json_ready[2], json_user_info, json_config, json_custom_dates, json_date_reader, json_date_strategy, json_formatting;
    uint32_t json_off[2];
    int field_arena_ready[2];
    uint32_t byte_arena[2];
    uint32_t field_arena_off[2];
    const char *break_names[SW_MAX_BREAK];
    uint32_t break_labels[SW_MAX_BREAK];
    uint32_t continue_labels[SW_MAX_BREAK];
    SwCleanup *break_cleanup[SW_MAX_BREAK];
    unsigned char *repeat_exits[SW_MAX_BREAK];
    int break_depth, break_floor, in_defer;
    int nest_depth;
    int in_condition;
    SwTransformScope *transform;
    int cur_ret_type;
    int in_value_method;
    int has_observers;
    int retbuf_ready;
    uint32_t retbuf_off;
    const char *path;
} SwiftParser;


typedef struct {
    SwVal lv;
    SwVar tmp;
    SwVar *var;
    int cow;
} SwArrayMut;


typedef enum {
    SW_SK_WILD,
    SW_SK_BIND,
    SW_SK_CAST,
    SW_SK_INT,
    SW_SK_STRING,
    SW_SK_INTEGER_EXPR, SW_SK_ARRAY_EXPR,
    SW_SK_ENUM,
    SW_SK_NIL,
    SW_SK_SOME,
    SW_SK_TUPLE
} SwSKind;


typedef struct {
    SwSKind kind;
    int is_var;
    int line;
    int case_idx;
    uint16_t operand[2];
    long long value, upper;
    int range, closed;
    char name[48];
    int child_count;
    int child[SW_MAX_FIELDS];
} SwSPatNode;


typedef struct {
    SwSPatNode nodes[SW_SWPAT_MAX];
    int count;
} SwSPat;


typedef struct {
    char name[48];
    int type;
    SwVal val;
    int is_var;
} SwBinding;


typedef struct {
    SwBinding items[SW_MAX_BINDS];
    int count;
} SwBindings;

/* Internal entry points across the Swift frontend modules. */
void sw_nest_enter(SwiftParser *p, int line);
void sw_nest_leave(SwiftParser *p);
/* Keep wire IDs local to batches of complete functions. Leave headroom
 * for large synthesized bodies and for the optimizer's appended nodes. */
static inline void sw_batch_boundary(void) {
    if (!(g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL)))
        cf_native_batch_save(MAX_NODES / 8);
}

uint16_t sw_node(uint8_t op, uint8_t flags, uint8_t aux, uint16_t a, uint16_t b, uint16_t c, int32_t imm);
uint16_t sw_const(int64_t value);
void sw_ensure_retbuf(SwiftParser *p);
uint16_t sw_retbuf_addr(SwiftParser *p);
void sw_ensure_arena(SwiftParser *p);
uint8_t sw_mem_aux_i64(void);
uint16_t sw_alloc_words(SwiftParser *p, int words, const char *what, int line);
uint32_t sw_array_alloc_site(SwiftParser *p, int capacity, const char *what, int line);
uint16_t sw_array_elem_addr(SwiftParser *p, uint16_t base, uint16_t index, int line);
void sw_array_copy(SwiftParser *p, uint16_t dest, uint16_t src, int capacity, int line);
int sw_const_eval(uint16_t wire, long long *out, int depth);
void sw_array_check_index(SwiftParser *p, int capacity, SwVal index, int line);
uint16_t sw_alloc_object(SwiftParser *p, SwClass *cd, int line);
SwVal sw_call_argument(SwiftParser *p, SwFunc *f, unsigned i, SwVal arg,
                       SwBorrow *borrowed, unsigned *nborrow, int line);
SwVal sw_dispatch_async(SwiftParser *p, SwVal queue, int line);
SwVal sw_work_item(SwiftParser *p, int line);
SwVal sw_main_callback(SwiftParser *p, uint16_t callback, SwVal args, int line);
SwVal sw_call_callback_raw(SwiftParser *p, uint16_t target, SwVal arg, int result, int line, int native);
SwVal sw_call_callback(SwiftParser *p, uint16_t target, SwVal arg, int result, int line, int native);
SwVal sw_call_flat(SwiftParser *p, unsigned core, const uint16_t *flat, unsigned nf, int ret_type, SwBorrow *borrowed, unsigned nborrow, int line);
uint16_t sw_call_raw(SwiftParser *p, unsigned core, const uint16_t *flat, unsigned nf, int line);
uint16_t sw_glob_addr(uint32_t off);
uint32_t sw_global_alloc(SwiftParser *p, const char *name, uint32_t size, uint32_t align, CType type);
uint32_t sw_actor_mailbox_alloc(SwiftParser *p, const char *name, uint32_t depth);
uint32_t sw_actor_reply_off(SwiftParser *p);
uint32_t sw_actor_tid_off(SwiftParser *p);
int sw_cap_core(SwiftParser *p, CfRtCap cap);
void sw_emit_cap_bodies(SwiftParser *p);
uint16_t sw_cap_call(SwiftParser *p, CfRtCap cap, const uint16_t *args, unsigned nargs, int line);
uint16_t sw_cap_call_checked(SwiftParser *p, CfRtCap cap, const uint16_t *args, unsigned nargs, int line);
uint16_t sw_actor_norm(uint16_t value, uint8_t bits, bool uns);
void sw_actor_send_word(SwiftParser *p, uint32_t mbox_off, uint16_t value, int line);
uint16_t sw_actor_recv_word(SwiftParser *p, uint32_t mbox_off, int line);
void sw_actor_wait_ready(SwiftParser *p, uint32_t mbox_off, int line);
uint16_t sw_actor_low32(uint16_t wire);
uint16_t sw_actor_high32(uint16_t wire);
void sw_actor_send_int(SwiftParser *p, uint32_t mbox_off, uint16_t value, int line);
unsigned sw_actor_scratch(SwiftParser *p);
uint16_t sw_actor_recv_int(SwiftParser *p, uint32_t mbox_off, int line);
void sw_actor_send_request(SwiftParser *p, uint32_t mbox_off, int method_id, uint16_t token, const uint16_t *flat, unsigned nargs, int line);
uint16_t sw_actor_recv_token(SwiftParser *p, uint32_t mbox_off, int line);
void sw_actor_store_reply(SwiftParser *p, uint16_t token, uint16_t value);
uint16_t sw_actor_await_token(SwiftParser *p, uint16_t want_token, int line);
void sw_actor_wait_slot_if_pending(SwiftParser *p, int sid, int line);
SwVal sw_actor_await_pending(SwiftParser *p, SwVar *v, int line);
int sw_extern_id(SwiftParser *p, const char *name, CType ret, uint8_t nparams, const CType *params);
uint16_t sw_extern_call(SwiftParser *p, const char *name, CType ret, const uint16_t *args, uint8_t nparams, const CType *ptypes, int line);
unsigned sw_new_slot(IPCore *core);
uint16_t sw_read_slot(unsigned slot);
void sw_write_slot(unsigned slot, uint16_t value);
int sw_type_intern(SwiftParser *p, SwTKind kind, int ref, int inner);
void sw_qualify_type(SwiftParser *p, char *name, size_t cap);
const char *sw_scope_name(SwiftParser *p);
int sw_named_type(SwiftParser *p, const char *name);
void sw_layout_struct(SwiftParser *p, SwStruct *sd);
void sw_layout_enum(SwiftParser *p, SwEnum *en);
int sw_type_lookup(SwiftParser *p, const char *name, int line);
int sw_type_nvals(SwiftParser *p, int type);
int sw_is_struct(SwiftParser *p, int type);
int sw_is_class(SwiftParser *p, int type);
int sw_is_protocol(SwiftParser *p, int type);
int sw_is_bool(SwiftParser *p, int type);
int sw_is_optional(SwiftParser *p, int type);
int sw_is_enum(SwiftParser *p, int type);
SwVal sw_actor_instance(SwiftParser *p, SwActor *ac, int i, int line);
int sw_is_actor(SwiftParser *p, int type);
int sw_is_array(SwiftParser *p, int type);
int sw_is_range(SwiftParser *p, int type);
int sw_is_string(SwiftParser *p, int type);
int sw_inference_pattern(SwiftParser *p, int type);
int sw_generic_infer_actual(SwiftParser *p, int actual);
uint32_t sw_ensure_field_arena(SwiftParser *p);
int sw_optional_aggregate_leaf(SwiftParser *p, int type);
uint16_t sw_optional_safe_count_wires(SwiftParser *p, int type, SwVal value, int line);
uint16_t sw_optional_safe_count_slots(SwiftParser *p, int type, SwVar *v, int line);
SwVal sw_materialize_field_payload(SwiftParser *p, SwVal value, int type, int line);
SwVal sw_copy_aggregate_field(SwiftParser *p, SwVal value, int type, int line);
void sw_copy_value_param(SwiftParser *p, SwVar *v, int type, int line);
void sw_store_optional_aggregate(SwiftParser *p, SwVar *v, SwVal value, int line);
int sw_is_param(SwiftParser *p, int type);
int sw_type_has_param(SwiftParser *p, int type);
SwVal sw_optional_none(SwiftParser *p, int want, int line);
SwVal sw_dot_none_value(SwiftParser *p, int want, int line);
SwVal sw_convert_some(SwiftParser *p, SwVal v, int want, int line);
int sw_float_property(const SwVal *v, const char *field, SwVal *out);
SwVal sw_float_convert(SwiftParser *p, SwVal value, int type, int line);
uint16_t sw_double_bits(SwiftParser *p, uint16_t wire, int to_float);
SwVal sw_exact_integer(SwiftParser *p, SwVal v, SwTKind kind, int line);
SwVal sw_checked_integer(SwiftParser *p, SwVal v, SwTKind kind, int line);
SwVal sw_convert(SwiftParser *p, SwVal v, int want, int line);
int sw_is_id_start(char c);
int sw_is_id(char c);
int sw_lex_string_chunk(SwLexer *l, int closing, int hashes, char *out, int *len);
SwVal sw_literal_value(SwiftParser *p, const SwToken *tok, int line);
void sw_next(SwLexer *l);
void sw_conditions(SwLexer *l, SwSkip *skips, int capacity);
void sw_expect_word(SwiftParser *p, const char *word);
void sw_expect_sym(SwiftParser *p, const char *text);
int sw_accept_sym(SwiftParser *p, const char *text);
void sw_reject_generic_suffix(SwiftParser *p, const char *what, int line);
void sw_tuple_label(SwiftParser *p, char labels[][48], int index);
SwInitializer *sw_decoder_initializer(SwiftParser *p, SwInitializer *init);
int sw_struct_field_index(const SwStruct *sd, const char *name);
int sw_tuple_type(SwiftParser *p, const int *types, char labels[][48], int n, int line);
int sw_active_type(SwiftParser *p, const char *name);
int sw_thrown_type(SwiftParser *p, int line);
int sw_escaping_attribute(SwiftParser *p);
int sw_callback_parameters(SwiftParser *p, const int *types, int n);
SwVal sw_convert_collection(SwiftParser *p, SwVal input, int want, unsigned *valid, int line);
SwVal sw_any_project(SwiftParser *p, SwVal value, int type, int test, int forced, int line);
int sw_parse_base_type(SwiftParser *p);
int sw_memory_layout(SwiftParser *p, int line);
int sw_simd_width(SwiftParser *p, const char *name);
int sw_simd_type(SwiftParser *p, int width, int line);
int sw_parse_type(SwiftParser *p);
int sw_stored_type(SwiftParser *p, SwDeferredType *deferred, const char *name);
int sw_resolve_stored_type(SwiftParser *p, const SwDeferredType *deferred);
void sw_resolve_generic_fields(SwiftParser *p, SwGenericType *gt);
int sw_find_alias_type(SwiftParser *p, int type_id, const char *name);
int sw_find_param_assoc(SwiftParser *p, int ncon, const int *constraints, const char *aname, int *out_proto, int *out_assoc);
int sw_type_conforms(SwiftParser *p, int type_id, int proto_idx);
int sw_subst_type(SwiftParser *p, int t, const int *args, int nargs);
void sw_check_generic_constraints(SwiftParser *p, const char *gname, char tnames[SW_MAX_GEN_PARAMS][48], int ntypes, int nconstraints[SW_MAX_GEN_PARAMS], int constraints[SW_MAX_GEN_PARAMS][SW_MAX_CONSTRAINTS], const int *args, int line);
void sw_type_display(SwiftParser *p, int t, char *out, size_t cap);
void sw_check_generic_equalities(SwiftParser *p, const char *gname, int neq, const int *eq_lhs, const int *eq_rhs, const int *args, int nargs, int line);
void sw_attach_extension_method(SwiftParser *p, SwStruct *sd, SwGenMethod *gm);
void sw_gen_method_to_func(SwiftParser *p, const SwGenMethod *gm, const int *args, int nargs, SwFunc *f, int line);
void sw_instantiate_generic_type_method(SwiftParser *p, int tpl, const SwGenMethod *gm, const int *args, int nargs, int owner_kind, int owner_index, int method_index, SwFunc *m, int line);
void sw_instantiate_generic_type_init(SwiftParser *p, int tpl, const SwGenMethod *gm, const int *args, int nargs, int owner_index, SwFunc *m, int line);
int sw_instantiate_generic_type(SwiftParser *p, SwGenericType *gt, const int *args, int nargs, int line);
void sw_specialize_initializer(SwiftParser *p, SwStruct *sd, SwGenericType *gt, int line);
void sw_emit_specialized_initializer(SwiftParser *p, SwStruct *sd);
SwVal sw_explicit_init(SwiftParser *p, int owner, int delegating, int line);
SwVal sw_struct_default(SwiftParser *p, SwStruct *sd, int i, int line);
SwVal sw_struct_field(SwiftParser *p, SwVal v, int fi);
void sw_store_lazy(SwiftParser *p, SwVar *v, SwVal value, int line);
void sw_lazy_local(SwiftParser *p, int line);
SwVal sw_read_var(SwiftParser *p, SwVar *v);
void sw_write_var(SwiftParser *p, SwVar *v, SwVal value);
int sw_lv_valid(SwVal v);
int sw_lv_direct_local(SwiftParser *p, SwVal v);
void sw_store_binding(SwiftParser *p, SwVal lv, SwVal value, int line);
void sw_lv_store_wires(SwiftParser *p, SwVal lv, SwVal value, int line);
int sw_mutable_receiver(SwiftParser *p, SwVal v);
void sw_lv_store_value(SwiftParser *p, SwVal lv, SwVal value, int line);
SwVar *sw_find_var(SwiftParser *p, const char *name);
SwVar *sw_var(SwiftParser *p, const char *name, int line);
SwFunc *sw_protocol_static(SwiftParser *p, int owner, const SwToken *member);
int sw_emit_protocol_statics(SwiftParser *p);
SwFunc *sw_func(SwiftParser *p, const char *name);
SwGeneric *sw_generic(SwiftParser *p, const char *name);
SwStruct *sw_struct_find(SwiftParser *p, const char *name);
SwEnum *sw_enum_find(SwiftParser *p, const char *name);
SwClass *sw_class_find(SwiftParser *p, const char *name);
SwGenericType *sw_gen_type_find(SwiftParser *p, const char *name);
enum { SW_SET_DEFAULT, SW_SET_PRIVATE, SW_SET_FILE, SW_SET_INTERNAL };
int sw_member_access(SwiftParser *p);
void sw_contextual_number(SwToken *token, int type);
int sw_source_file(int line);
int sw_source_owner(int line);
int sw_import_kind(const char *name);
int sw_source_module(const char *name);
void sw_compile_unit(const char *source, const char *path);
int sw_struct_setter_visible(SwiftParser *p, SwStruct *sd, int fi, int line);
int sw_class_setter_visible(SwiftParser *p, SwClass *cd, int fi, int line);
int sw_class_field_index(SwClass *cd, const char *name);
int sw_class_member_index(SwClass *cd, const char *name, int getter);
const char *sw_view_type_name(int ref);
int sw_class_method_index(SwClass *cd, const char *name);
SwActor *sw_actor_find(SwiftParser *p, const char *name);
SwVal sw_actor_isolated_field(SwiftParser *p, SwVar *self, int fi, int line);
int sw_actor_field_index(SwActor *ac, const char *name);
int sw_actor_method_index(SwActor *ac, const char *name);
int sw_actor_total_instances(SwiftParser *p);
SwActorInstance *sw_actor_first_instance(SwiftParser *p);
SwProtocol *sw_new_protocol(SwiftParser *p, const char *name, int line);
const char *sw_delegate_protocol(const char *name);
SwProtocol *sw_protocol_requirement(SwiftParser *p, const char *name, int line);
SwProtocol *sw_protocol_find(SwiftParser *p, const char *name);
int sw_protocol_method_index(SwProtocol *pr, const char *name);
int sw_protocol_prop_index(SwProtocol *pr, const char *name);
int sw_struct_member_index(SwStruct *sd, const char *name, int getter);
int sw_struct_method_index(SwStruct *sd, const char *name);
int sw_enum_method_index(SwEnum *en, const char *name);
int sw_type_tag(SwiftParser *p, int type);
int sw_printf(void);
void sw_print_text(SwiftParser *p, const char *text);
void sw_emit_putchar(SwiftParser *p, uint16_t value);
void sw_print_value(SwiftParser *p, int type, SwVal value, int line);
void sw_detach_return(SwiftParser *p, int ret_type, SwVal *r, int line);
void sw_parse_noop(SwiftParser *p, int type, int line);
void sw_check_callback_defaults(SwiftParser *p);

SwVal sw_local_callback(SwiftParser *p, SwVar *local, int type, int line, SwCaptureUpdates *updates);
SwVal sw_argument_closure(SwiftParser *p, int type, int line, SwCaptureUpdates *updates);
SwVal sw_return_closure(SwiftParser *p, int type, int line);
SwVal sw_closure_value(SwiftParser *p, int type, int line);
int sw_emit_default_closures(SwiftParser *p);
void sw_emit_method_thunks(SwiftParser *p);
void sw_emit_pending_noops(SwiftParser *p);
SwVal sw_noop_value(SwiftParser *p, int type, int line);
int sw_environment_expr(SwiftParser *p);
SwVal sw_command_line_arguments(SwiftParser *p, int line);
SwVal sw_current_directory(SwiftParser *p, int line);
SwVal sw_environment_string(SwiftParser *p, SwVal key, SwVal fallback, int line);
SwVal sw_process_environment(SwiftParser *p, int line);
SwVal sw_default_struct(SwiftParser *p, int type, int pos, int line);
SwVal sw_default_argument(SwiftParser *p, SwFunc *f, int index, int line);
unsigned sw_fill_defaults(SwiftParser *p, SwFunc *f, SwVal *args, unsigned count, int line);
SwVal sw_call(SwiftParser *p, SwFunc *f, SwVal *args, unsigned nargs, int line);
void sw_generic_infer_types(SwiftParser *p, SwGeneric *g, SwVal *args, unsigned nargs, int line, int *types);
SwFunc *sw_generic_instantiate(SwiftParser *p, SwGeneric *g, SwVal *args, unsigned nargs, int line);
int sw_precedence(const char *op);
void sw_labeled_args(SwiftParser *p, SwVal *args, unsigned *out_n, int line, char labels[16][48]);
void sw_parse_call_args(SwiftParser *p, SwVal *args, unsigned *out_n, int line);
void sw_subclass_block(SwiftParser *p, SwClass *cd, int line);
void sw_convenience_block(SwiftParser *p, SwClass *cd, int line);
void sw_delegate_class_init(SwiftParser *p, SwClass *cd, int line);
SwVal sw_make_class_with_init(SwiftParser *p, SwClass *cd, SwFunc *init, SwVal *args, unsigned nargs, int line);
SwVal sw_class_construct(SwiftParser *p, SwClass *cd, int line);
void sw_class_subscript_setter(SwFunc *setter, SwFunc *getter);
SwVal sw_class_subscript(SwiftParser *p, SwVal base, int write, int line);
SwVal sw_class_call_method(SwiftParser *p, SwClass *cd, SwFunc *m, uint16_t self_wire, int line);
SwVal sw_value_call_method(SwiftParser *p, int type_id, const char *type_name, SwFunc *m, SwVal self, int line);
void sw_check_class_isolation(SwiftParser *p, SwClass *cd, int line);
SwVal sw_promote_weak_field(SwiftParser *p, int ft, uint16_t obj, int line);
SwVal sw_read_class_storage(SwiftParser *p, SwClass *cd, int fi, uint16_t ptr, int line);
SwVal sw_class_load_field(SwiftParser *p, SwClass *cd, int fi, uint16_t ptr, int line);
void sw_proto_case(SwiftParser *p, uint16_t tag_wire, int tag, SwFunc *impl, int ret_type, uint16_t ptr, int boxed_words, const uint16_t *argflat, unsigned narg, unsigned *result_slots, int nret, uint32_t end, int line);
void sw_proto_case_mut_value(SwiftParser *p, uint16_t tag_wire, int tag, SwFunc *impl, int ret_type, uint16_t ptr, int self_n, const uint16_t *argflat, unsigned narg, unsigned *result_slots, int nret, unsigned updated_ptr_slot, uint32_t end, int line);
void sw_proto_case_default(SwiftParser *p, uint16_t tag_wire, int tag, SwFunc *impl, uint16_t ptr, const uint16_t *argflat, unsigned narg, unsigned *result_slots, int nret, uint32_t end, int line);
SwFunc *sw_proto_default_impl(SwiftParser *p, SwFunc *orig, SwVal *args, unsigned nargs, int line);
SwVal sw_proto_call(SwiftParser *p, SwProtocol *pr, SwFunc *req, SwVal receiver, SwVal *args, unsigned nargs, int line);
SwProtocol *sw_proto_default_for_type(SwiftParser *p, int type, const char *name, SwFunc **out);
SwVal sw_concrete_proto_call(SwiftParser *p, SwProtocol *pr, SwFunc *req, SwVal self, int line);
SwVal sw_proto_get_property(SwiftParser *p, SwProtocol *pr, SwProtoProp *prop, SwVal receiver, int line);
uint16_t sw_proto_set_property(SwiftParser *p, SwProtocol *pr, SwProtoProp *prop, SwVal receiver, SwVal value, int line);
uint16_t sw_scalar(SwiftParser *p, SwVal v, const char *where, int line);
uint16_t sw_int_wire(SwiftParser *p, SwVal v, const char *where, int line);
void sw_actor_check_result(SwiftParser *p, SwActor *ac, SwFunc *f, int line);
int sw_actor_value_type(SwiftParser *p, int type);
int sw_actor_method_args(SwiftParser *p, SwActor *ac, int mi, SwVal *args, unsigned *nargs, int line);
void sw_actor_writeback(SwiftParser *p, SwFunc *f, SwVal *args, const uint16_t *direct, int line);
unsigned sw_actor_prepare_args(SwiftParser *p, SwActor *ac, SwFunc *f, SwVal *args, unsigned nargs, int line, uint16_t *flat);
uint16_t sw_actor_roundtrip(SwiftParser *p, uint32_t mbox_off, int method_id, const uint16_t *flat, unsigned nargs, int line);
void sw_actor_send_method(SwiftParser *p, SwActor *ac, int method_id, uint16_t handle, const uint16_t *flat, unsigned nargs, uint16_t token, int line);
SwVal sw_actor_construct(SwiftParser *p, SwActor *ac, int line);
SwVal sw_actor_block_call(SwiftParser *p, SwActorBlock *block, int line);
void sw_isolated_args(SwiftParser *p, SwFunc *m, char labels[16][48], SwVal *args, unsigned *n, int line);
SwVal sw_isolated_method(SwiftParser *p, SwActor *ac, int mi, int line);
SwVal sw_isolated_call(SwiftParser *p, SwFunc *f, SwVal *args, unsigned n, int line);
SwVal sw_actor_call_method(SwiftParser *p, SwActor *ac, int mi, SwVal receiver, int line);
uint16_t sw_bool_wire(SwiftParser *p, SwVal v, const char *where, int line);
uint16_t sw_cond(SwiftParser *p, SwVal v, int line);
int sw_enum_case_index(SwiftParser *p, SwEnum *en, const char *name, int line);
int sw_raw_case_map(SwiftParser *p, SwEnum *en);
SwVal sw_enum_raw_string(SwiftParser *p, SwVal value, int line);
SwVal sw_enum_value(SwiftParser *p, SwEnum *en, int ci, int line);
uint16_t sw_range_bound(SwiftParser *p, SwVal range, int index, const char *what, int line);
void sw_array_slice_copy(SwiftParser *p, uint16_t dest, uint16_t src, uint16_t start, uint16_t count, int line);
SwVal sw_array_slice(SwiftParser *p, SwVal array, SwVal range, int line);
SwVal sw_dictionary_pairs(SwiftParser *p, int line);
int sw_dict_type(SwiftParser *p, int key, int value, int line);
SwVal sw_coalesce(SwiftParser *p, SwVal left, int prec, int line);
SwVal sw_dict_default_modify(SwiftParser *p, SwVal dict, SwVal key, int line);
uint16_t sw_dict_position(SwiftParser *p, SwVal dict, SwVal key, uint16_t *index, int line);
SwVal sw_dict_access(SwiftParser *p, SwVal dict, SwVal key, const SwVal *update, int line);
SwVal sw_collection_clear(SwiftParser *p, SwVal v, int line);
SwVal sw_dict_member(SwiftParser *p, SwVal dict, const char *name, int line);
int sw_array_type(SwiftParser *p, int elem, int line);
int sw_set_type(SwiftParser *p, int elem, int line);
int sw_set_insert_type(SwiftParser *p, int elem, int line);
SwVal sw_set_update(SwiftParser *p, SwVal set, SwVal key, int insert, int line);
SwVal sw_set_operation(SwiftParser *p, SwVal set, const char *member, int line);
SwVal sw_set_disjoint(SwiftParser *p, SwVal set, SwVal other, int line);
SwVal sw_set_union(SwiftParser *p, SwVal set, SwVal other, int line);
SwVal sw_rebase_slice(SwiftParser *p, SwVal v, int line);
SwVal sw_make_set(SwiftParser *p, int type, SwVal array, int line);
int sw_any_payload(SwiftParser *p, int type);
SwVal sw_void_value(void);
uint16_t sw_field_arena_alloc_words(SwiftParser *p, uint16_t words, int line);
void sw_array_receiver_ok(SwiftParser *p, SwVal v, const char *name, int line, SwArrayMut *m);
void sw_array_mut_commit(SwiftParser *p, SwArrayMut *m, int line);
uint16_t sw_value_array_index(SwiftParser *p, SwVal v, SwVal index, int line);
void sw_assign_element_field(SwiftParser *p, SwVal array, SwVal index, int line);
void sw_array_assign_lvalue(SwiftParser *p, SwVal recv, SwVal index, SwVal value, int line);
void sw_array_forget_capacity(SwiftParser *p, SwVar *v);
SwVal sw_array_is_empty(SwiftParser *p, SwVal v, int line);
int sw_collection_element(SwiftParser *p, int type);
uint16_t sw_sequence_address(SwiftParser *p, SwVal v, uint16_t index, int width, int line);
SwVal sw_array_first_last(SwiftParser *p, SwVal v, int last, int predicate, int line);
typedef enum { SW_MAP, SW_COLLECT, SW_MAP_VALUES, SW_FLAT_MAP, SW_COMPACT_MAP, SW_FILTER, SW_LAZY_FILTER, SW_REMOVE_WHERE, SW_FIRST_INDEX, SW_LAST_INDEX, SW_ALL_SATISFY, SW_COUNT_WHERE, SW_PREFIX_COUNT, SW_REDUCE, SW_FOR_EACH } SwTransform;
SwVal sw_transform_statements(SwiftParser *p, int declared, int elem, int compact, int line);
SwVal sw_with_data_bytes(SwiftParser *p, SwVal data, int line);
SwVal sw_transform_body(SwiftParser *p, int declared, int elem, int compact, int line);
uint16_t sw_character_predicate(SwiftParser *p, SwVal item, int line);
SwVal sw_optional_transform(SwiftParser *p, SwVal input, int flat, int line);
SwVal sw_unary_transform(SwiftParser *p, SwVal item, int line);
SwFunc *sw_transform_function(SwiftParser *p, SwVal *items, unsigned count, int line);
SwVal sw_collect_view(SwiftParser *p, SwVal view, int line);
uint16_t sw_slice_count(SwiftParser *p, int drop, int line);
SwVal sw_lazy_member(SwiftParser *p, SwVal input, const char *field, int line);
SwVal sw_array_transform(SwiftParser *p, SwVal input, SwTransform op, int line);
SwVal sw_array_contains(SwiftParser *p, SwVal v, int line);
SwVal sw_nested_array_append(SwiftParser *p, SwVal outer, SwVal row, uint16_t pos, int line);
SwVal sw_data_concat(SwiftParser *p, SwVal v, SwVal item, int line);
SwVal sw_data_range(SwiftParser *p, SwVal data, int line);
SwVal sw_data_append(SwiftParser *p, SwVal v, int line);
SwVal sw_value_array_remove(SwiftParser *p, SwVal v, const char *name, int line);
SwVal sw_value_array_insert(SwiftParser *p, SwVal v, int insert, int line);
SwVal sw_array_append(SwiftParser *p, SwVal v, int line);
SwVal sw_array_remove_last(SwiftParser *p, SwVal v, int line);
SwVal sw_array_insert(SwiftParser *p, SwVal v, int line);
SwVal sw_array_remove_at(SwiftParser *p, SwVal v, int line);
SwVal sw_array_remove_all(SwiftParser *p, SwVal v, int line);
SwVal sw_array_method_call(SwiftParser *p, SwVal v, const char *name, int line);
uint32_t sw_string_alloc_site(SwiftParser *p, int capacity, const char *what, int line);
SwVal sw_string_first(SwiftParser *p, SwVal value, int line);
uint16_t sw_utf8_next(uint16_t i, uint16_t lead);
uint16_t sw_utf8_length(SwiftParser *p, SwVal value, int bytes, int line);
SwVal sw_string_value(SwiftParser *p, const char *text, int len, int line);
SwVal sw_string_join(SwiftParser *p, SwVal array, SwVal sep, int line);
uint16_t sw_string_buffer(SwiftParser *p, uint16_t site, uint16_t count, int line);
void sw_string_store(SwiftParser *p, SwVar *v, SwVal value, int line);
SwVal sw_string_concat(SwiftParser *p, SwVal a, SwVal b, int line);
SwVal sw_int_to_string(SwiftParser *p, uint16_t value, int uns, int line);
SwVal sw_double_string(SwiftParser *p, SwVal number, int line);
SwVal sw_error_text(SwiftParser *p, SwVal v, int localized, int line);
SwVal sw_stringify(SwiftParser *p, SwVal v, int line);
SwVal sw_string_literal_expr(SwiftParser *p, SwToken tok);
uint16_t sw_string_cmp(SwiftParser *p, SwVal a, SwVal b, int line);
SwVal sw_string_compare(SwiftParser *p, SwVal a, SwVal b, const char *op, int line);
SwVal sw_zip_predicate(SwiftParser *p, int line);
uint16_t sw_array_equal_wire(SwiftParser *p, SwVal a, SwVal b, int line);
SwVal sw_string_has_affix(SwiftParser *p, SwVal s, SwVal affix, int suffix, int line);
SwVal sw_string_contains(SwiftParser *p, SwVal s, SwVal needle, int line);
SwVal sw_regex_literal(SwiftParser *p, SwToken token);
SwVal sw_string_regex(SwiftParser *p, SwVal text, int type, const char *method, int line);
SwVal sw_trim_view(SwiftParser *p, SwVal s, int spaces, int newlines, int json, int line);
SwVal sw_string_trim(SwiftParser *p, SwVal s, int spaces, int newlines, int line);
SwVal sw_string_case(SwiftParser *p, SwVal s, int upper, int line);
SwVal sw_string_replace(SwiftParser *p, SwVal s, SwVal from, SwVal to, int line);
int sw_parse_generic_type_args(SwiftParser *p, SwGenericType *gt, int line);
void sw_infer_bind(SwiftParser *p, int pat, int actual, int *bound, int *types, int ntypes, char tnames[SW_MAX_GEN_PARAMS][48], const char *name, int line);
SwVal sw_generic_struct_construct(SwiftParser *p, SwGenericType *gt, int explicit_tid, int line);
SwVal sw_generic_class_construct(SwiftParser *p, SwGenericType *gt, int explicit_tid, int line);
SwVal sw_decoder_info(SwiftParser *p, SwVal decoder, int line);
SwVal sw_new_json_encoder(SwiftParser *p, int line);
int sw_json_options(SwiftParser *p, int writing, int encoder, int line);
SwVal sw_json_format_result(SwiftParser *p, SwVal out, uint16_t options, int line);
void sw_json_date_strategy(SwiftParser *p, SwVal encoder, int line);
SwVal sw_single_encode(SwiftParser *p, SwVal container, const char *name, int line);
SwVal sw_base64_string(SwiftParser *p, SwVal bytes, int line);
SwVal sw_json_encode(SwiftParser *p, SwVal encoder, int line);
SwVal sw_take_call_result(SwiftParser *p, uint16_t call, int ret_type, SwBorrow *borrowed, unsigned nborrow);
void sw_retain_value(SwiftParser *p, SwVal value, int line);
void sw_release_value(SwiftParser *p, SwVal value, int line);
SwVal sw_call_target(SwiftParser *p, unsigned core, uint16_t target, const uint16_t *flat,
                     unsigned nf, int ret_type, SwBorrow *borrowed, unsigned nborrow, int line);
/* Reserve room for a receiver and sixteen explicit Swift parameters.
 * Large values travel as a borrowed address and are unpacked into private
 * slots in the callee. Callers and callees must use the same threshold. */
static inline int sw_indirect_value(int words) {
    return words > MAX_CALL_ARGS / 17 && !(g_cf.cli_flags & CLI_VERILOG);
}

static inline int sw_value_arg_count(int words) {
    return sw_indirect_value(words) ? 1 : words;
}

unsigned sw_pack_value(SwiftParser *p, const SwVal *value, uint16_t *args, int indirect, int line);
unsigned sw_value_args(SwiftParser *p, const SwVal *value, uint16_t *args, int line);
uint16_t sw_stack_buffer(SwiftParser *p, unsigned bytes);
SwVal sw_with_pointer(SwiftParser *p, int line);
SwVal sw_with_c_string(SwiftParser *p, SwVal value, int line);
SwVal sw_pointer_member(SwiftParser *p, SwVal value, const char *name, int line);
int sw_posix_primary(SwiftParser *p, const char *name, SwVal *out, int line);
uint16_t sw_errno_address(SwiftParser *p, int line);
SwVal sw_lstat(SwiftParser *p, int line);
SwVal sw_parse_double(SwiftParser *p, SwVal text, int line);
uint16_t sw_c_string_argument(SwiftParser *p, SwVal value, int line);
uint16_t sw_packed_bytes(SwiftParser *p, SwVal value, int path, int line);
uint16_t sw_call_import(SwiftParser *p, int eid, const uint16_t *args, uint8_t nparams);
uint16_t sw_view_instance(SwiftParser *p, SwClass *cd, int line);
void sw_super_init(SwiftParser *p, int coder, int line);
uint16_t sw_objc_instance(SwiftParser *p, SwClass *cd, int line);
void sw_objc_reference(SwiftParser *p, uint16_t object, int retain);
SwVal sw_layer_property(SwiftParser *p, SwVal target, const char *name, int write, int line);
void sw_texture_descriptor_set(SwiftParser *p, SwVal target, const char *name, int line);
void sw_controller_set_view(SwiftParser *p, SwVar *self, int line);
void sw_path_width(SwiftParser *p, SwVal path, int line);
void sw_window_set(SwiftParser *p, SwVal window, const char *field, int line);
void sw_view_property_set(SwiftParser *p, SwVal v, int property, int line);
void sw_alert_set(SwiftParser *p, SwVal v, const char *field, int line);
void sw_notification_set(SwiftParser *p, SwVal target, const char *name, int line);
SwVal sw_calendar_zone(SwiftParser *p, SwVal cal, SwVal zone, int line);
SwVal sw_iso_options(SwiftParser *p, int line);
void sw_formatter_set(SwiftParser *p, SwVal formatter, const char *name, SwVal value, int line);
SwVal sw_components_set(SwiftParser *p, SwVal receiver, const char *name, SwVal value, int line);
void sw_request_set(SwiftParser *p, SwVal request, const char *field, int line);
void sw_session_config_set(SwiftParser *p, SwVal config, const char *field, int line);
void sw_task_delegate_set(SwiftParser *p, SwVal task, SwVal value, int line);
SwVal sw_load_weak(SwiftParser *p, int type, uint16_t obj, int line);
void sw_readability_set(SwiftParser *p, SwVal handle, int line);
void sw_process_set(SwiftParser *p, SwVal process, const char *name, SwVal value, int line);
SwVal sw_cocoa_error_code(SwiftParser *p, int line);
SwVal sw_url_error_code(SwiftParser *p, int line);
SwVal sw_url_response(SwiftParser *p, int line);
SwVal sw_response_member(SwiftParser *p, SwVal response, const char *name, int line);
SwVal sw_relative_file_url(SwiftParser *p, SwVal path, uint16_t directory, SwVal base, int line);
SwVal sw_file_url(SwiftParser *p, int line);
SwVal sw_url_operation(SwiftParser *p, SwVal value, const char *selector, SwVal *suffix, uint16_t directory, int line);
SwVal sw_url_member(SwiftParser *p, SwVal url, const char *name, int line);
SwVal sw_make_uuid(SwiftParser *p, int line);
SwVal sw_uuid_string(SwiftParser *p, SwVal uuid, int line);
SwVal sw_primary(SwiftParser *p);
SwVal sw_optional_payload(SwiftParser *p, SwVal v, int line);
SwVal sw_postfix(SwiftParser *p, int stop_kind);
enum { SW_ASYNC = 1, SW_THROWS = 2 };
typedef struct SwCatch {
    int label;
    unsigned first, status;
    SwCleanup *cleanup;
    unsigned char deferred[SW_MAX_VARS];
    int reached;
} SwCatch;

void sw_propagate(SwiftParser *p, uint16_t status, int line);
void sw_catch_jump(SwiftParser *p, uint16_t status, int line);
int64_t sw_integer_bound(SwiftParser *p, int type, int maximum);
int sw_geometry_type(SwiftParser *p, int type);
int sw_fixed_integer(SwiftParser *p, int type);
int sw_is_error(SwiftParser *p, int type);
void sw_error_match(SwiftParser *p, uint16_t status, int type, uint32_t next);
uint16_t sw_error_status(SwiftParser *p, SwVal error, int line);
#define SW_CANCELLED 2
static inline uint16_t sw_effect_success(uint16_t status) {
    return sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, status, sw_const(1), WIRE_NONE, 0);
}
void sw_cancel(SwiftParser *p, int line);
SwVal sw_effect_result(SwiftParser *p, SwVal value, int mode, int line);
int sw_stream_type(SwiftParser *p, int throwing, int member, int line);
SwVal sw_make_stream(SwiftParser *p, int throwing, int line);
SwVal sw_session_byte_buffer(SwiftParser *p, SwVal bytes);
void sw_cancel_url_task(SwiftParser *p, uint16_t task);
void sw_stream_termination(SwiftParser *p, SwVal writer, int line);
SwVal sw_stream_next(SwiftParser *p, SwVal v, int line);
SwVal sw_stream_member(SwiftParser *p, SwVal v, const char *name, int line);
int sw_async_handle_type(SwiftParser *p, SwTKind kind, int line);
void sw_emit_task_key(SwiftParser *p);
void sw_emit_url_callbacks(SwiftParser *p);
void sw_emit_completion_callbacks(SwiftParser *p);
uint16_t sw_native_block(SwiftParser *p, unsigned *core, uint16_t context, int line);
SwVal sw_directory_next(SwiftParser *p, SwVal entries, int line);
uint16_t sw_completion_block(SwiftParser *p, unsigned *core, uint16_t *context, int line);
uint16_t sw_wait_data_task(SwiftParser *p, uint16_t context, uint16_t task, int line);
uint16_t sw_wait_completion(SwiftParser *p, uint16_t context, int line);
SwVal sw_clock_sleep(SwiftParser *p, int line);
SwVal sw_current_task(SwiftParser *p, int line);
SwVal sw_task_group_member(SwiftParser *p, SwVal group, const char *name, int line);
SwVal sw_deadline_group(SwiftParser *p, int line);
SwVal sw_make_task(SwiftParser *p, int line);
SwVal sw_task_member(SwiftParser *p, SwVal task, const char *name, int line);
SwVal sw_task_value(SwiftParser *p, SwStaticLet *item, int bind, int line);
SwVal sw_with_continuation(SwiftParser *p, int mode, int line);
SwVal sw_resume(SwiftParser *p, SwVal handle, int line);
SwVal sw_unary(SwiftParser *p);
void sw_emit_equalities(SwiftParser *p);
uint16_t sw_corrupt_data(SwiftParser *p, SwVal description, int line);
void sw_emit_json_decoders(SwiftParser *p);
void sw_emit_json_encoders(SwiftParser *p);
uint16_t sw_equal_value_wire(SwiftParser *p, int type, SwVal a, SwVal b, int line);
int sw_duration_unit(SwiftParser *p, int line);
int sw_dispatch_uptime_expr(SwiftParser *p);
SwVal sw_dispatch_uptime(SwiftParser *p, int line);
SwVal sw_clock_now(SwiftParser *p, int line);
SwVal sw_current_calendar(SwiftParser *p, int line);
SwVal sw_date_now(SwiftParser *p, int line);
SwVal sw_date_from_interval(SwiftParser *p, const char *label, SwVal interval, int line);
SwVal sw_date_init(SwiftParser *p, int line);
SwVal sw_date_member(SwiftParser *p, SwVal date, const char *field, int line);
SwVal sw_binary(SwiftParser *p, SwVal left, const char *op, SwVal right, int line);
SwVal sw_short_circuit(SwiftParser *p, SwVal left, const char *op, int prec, int line);
SwVal sw_native_call(SwiftParser *p, SwFunc *f, SwVal *args, int line);
SwVal sw_expr(SwiftParser *p, int minprec);
SwVal sw_typed_expr(SwiftParser *p, int type);
int sw_is_option_set(SwiftParser *p, int type);
SwVal sw_option_value(SwiftParser *p, int type, uint16_t bits, int line);
void sw_release_locals(SwiftParser *p, unsigned first, int line);
void sw_cleanup_begin(SwiftParser *p, SwCleanup *scope);
void sw_cleanup_end(SwiftParser *p, SwCleanup *scope, int line);
void sw_emit_array_refs(SwiftParser *p);
int sw_managed_type(SwiftParser *p, int type);
void sw_owned_result(SwiftParser *p, SwVal value, int line);
void sw_emit_return(SwiftParser *p, int has_value, SwVal value, int line);
void sw_block(SwiftParser *p);
int sw_block_contents(SwiftParser *p, int has_result, int line);
int sw_function_block(SwiftParser *p, int has_result);
void sw_unpack_bytes(SwiftParser *p, uint16_t dst, uint16_t buf, uint16_t len, int line);
void sw_array_copy_dynamic(SwiftParser *p, uint16_t dest, uint16_t src, uint16_t count, int line);
int sw_array_const_count(uint16_t count, long long *out);
void sw_array_copy_count(SwiftParser *p, uint16_t dest, uint16_t src, uint16_t count, int capacity, int line);
void sw_array_store(SwiftParser *p, SwVar *v, SwVal value, int line);
void sw_add_local(SwiftParser *p, const char *name, int type, SwVal value, int line);
int sw_parse_pattern(SwiftParser *p, SwPat *pat);
void sw_bind_pattern(SwiftParser *p, const SwPat *pat, int node, SwVal value, int type, int line);
int sw_pattern_assign_ahead(const SwLexer *lex);
void sw_assign_pattern(SwiftParser *p, const SwPat *pat, int node, SwVal value, int type, int line);
void sw_condition_clauses(SwiftParser *p, uint32_t fail_label);
int sw_if(SwiftParser *p);
int sw_spat_add(SwSPat *sp, SwSKind kind, int line);
int sw_switch_pattern(SwiftParser *p, SwSPat *sp, int type, int bind_mode);
uint16_t sw_match_pattern(SwiftParser *p, const SwSPat *sp, int idx, int type, SwVal value, SwBindings *binds);
void sw_switch(SwiftParser *p);
void sw_enum_init_path(SwiftParser *p, int owner, int early);
void sw_enum_init_switch(SwiftParser *p, int owner);
SwVal sw_switch_expression(SwiftParser *p, int expected);
void sw_async_let_stmt(SwiftParser *p, int line);
void sw_for(SwiftParser *p);
int sw_assignment_ahead(const SwLexer *lex, int direct);
SwVal sw_parse_place_base(SwiftParser *p, int *saw_field, int *saw_bang, uint32_t *missing);
SwVal sw_initialized_self(SwiftParser *p, int line);
int sw_initializer_assignment(SwiftParser *p);
void sw_stmt(SwiftParser *p);
void sw_parse_protocol_constraints(SwiftParser *p, int *ncon, int constraints[SW_MAX_CONSTRAINTS], int line);
void sw_parse_type_param_list(SwiftParser *p, SwGeneric *g, const char *name, int line);
void sw_declare_generic_method(SwiftParser *p, SwFunc *m, const char *name, int owner_kind, int owner_index, int method_index, int is_mutating, int line);
void sw_parse_proto_list(SwiftParser *p, int *protos, int *nproto, const char *kind, const char *name, int line);
SwFunc *sw_find_getter(SwFunc *methods, int count, const char *name);
int sw_labeled_method(SwFunc *methods, char (*names)[16][48], int count, const char *name, int arity, char labels[][48]);
int sw_protocol_witness(SwProtocol *pr, SwFunc *req, SwFunc *methods, char (*labels)[16][48], int count);
int sw_methods_find(SwFunc *methods, int nmethods, const char *name, int arity);
void sw_parse_typealias(SwiftParser *p, int *naliases, char names[][48], int *types, int limit);
void sw_parse_gen_method(SwiftParser *p, SwGenMethod *gm, const char *mname, int is_mutating, int line);
void sw_declare_generic_init_template(SwiftParser *p, SwGenericType *gt, SwGenMethod *gm, int line);
void sw_parse_generic_type_body(SwiftParser *p, SwGenericType *gt);
void sw_declare_generic_type(SwiftParser *p, int kind, const char *name, int line);
int sw_subst_protocol_type(SwiftParser *p, int t, int naliases, char alias_names[SW_MAX_TYPEALIASES][48], int *alias_types, int line);
int sw_assoc_pattern_candidate(SwiftParser *p, int pat, int proto, int ai, int actual, int *out);
void sw_infer_conformer_associatives(SwiftParser *p, const char *kind, const char *name, SwFunc *methods, char (*labels)[16][48], int nmethods, SwField *fields, int nfields, int *protos, int nproto, int *naliases, char alias_names[SW_MAX_TYPEALIASES][48], int *alias_types, int line);
int sw_generic_constraints_equal(const SwGeneric *a, const SwGeneric *b, int k);
int sw_generic_templates_equal(const SwGeneric *a, const SwGeneric *b);
int sw_generic_requirement_matches(SwiftParser *p, const SwGeneric *req, const SwGeneric *got, int naliases, char alias_names[SW_MAX_TYPEALIASES][48], int *alias_types, int line);
void sw_validate_conformance(SwiftParser *p, const char *kind, const char *name, SwFunc *methods, char (*labels)[16][48], int nmethods, int *protos, int nproto, int naliases, char alias_names[SW_MAX_TYPEALIASES][48], int *alias_types, int line);
void sw_validate_all_conformers(SwiftParser *p);
void sw_enum_def(SwiftParser *p);
void sw_struct_def(SwiftParser *p);
void sw_local_type(SwiftParser *p);
void sw_skip_block(SwiftParser *p);
void sw_skip_definition(SwiftParser *p);
int sw_current_def_is_generic_type(SwiftParser *p);
void sw_parse_generic_skip(SwiftParser *p);
int sw_inout_type(SwiftParser *p, int type);
void sw_local_signature(SwiftParser *p, SwGenMethod *gm, int line);
void sw_template_signature(SwiftParser *p, SwGenMethod *gm, int line);
int sw_parse_signature(SwiftParser *p, char params[16][48], int ptypes[16], unsigned *out_nparams, int *out_ret, int line);
void sw_store_callable(SwFunc *f, const char *name, unsigned core, char params[16][48], int ptypes[16], unsigned nparams, int ret_type, int flat);
void sw_declare_generic_protocol_requirement( SwiftParser *p, SwProtocol *pr, SwFunc *req, const char *mname, int method_index, int is_mutating, int line);
int sw_parse_generic_protocol_default(SwiftParser *p, SwProtocol *pr, SwFunc *req, const char *mname, int line);
void sw_protocol_def(SwiftParser *p);
void sw_derive_struct(SwiftParser *p, SwStruct *sd);
int sw_hashable_field(SwiftParser *p, int type);
enum { SW_DERIVE_EQUAL, SW_DERIVE_ENCODE, SW_DERIVE_DECODE };
int sw_derivable_field(SwiftParser *p, int type, int coding);
void sw_resolve_reference_fields(SwiftParser *p);
void sw_resolve_protocols(SwiftParser *p);
void sw_declare_array_extensions(SwiftParser *p);
void sw_collect_extensions(SwiftParser *p);
void sw_extension_def(SwiftParser *p);
void sw_reserve_class_method(SwClass *cd, int line);
void sw_class_def(SwiftParser *p);
int sw_locale_identifier_expr(SwiftParser *p);
uint16_t sw_system_singleton(SwiftParser *p, SwTKind kind, int line);
int sw_native_singleton_type(SwiftParser *p);
void sw_actor_def(SwiftParser *p);
void sw_emit_actor_members(SwiftParser *p, SwActor *ac);
void sw_resolve_generic_functions(SwiftParser *p);
void sw_declare_generic_function(SwiftParser *p, SwToken name, int line);
void sw_access_modifier(SwiftParser *p);
int sw_native_decl(SwiftParser *p, int declare);
int sw_static_strings(SwiftParser *p, int owner, SwToken *items);
SwStaticLet *sw_static_let(SwiftParser *p, int owner, const char *name);
SwVal sw_static_value(SwiftParser *p, SwStaticLet *item, int line);
void sw_static_name(char *out, size_t capacity, const char *owner, const SwToken *member);
void sw_declare_function(SwiftParser *p, const char *owner);
void sw_emit_free_function_body(SwiftParser *p, const char *func_name, const char *core_name, unsigned core_id, char params[][48], int ptypes[], unsigned nparams, int ret_type, int flat, unsigned inout_mask, int has_result, int line, SwInitializer *initializer);
int sw_emit_generic_type_pending(SwiftParser *p);
void sw_emit_generic_instance(SwiftParser *p, int idx);
void sw_function(SwiftParser *p, const char *owner);
void sw_check_callable_sig(SwFunc *f, int ptypes[16], unsigned nparams, int ret_type, int line);
void sw_emit_default_callable(SwiftParser *p, SwProtocol *pr, SwFunc *f, char params[16][48], int ptypes[16], unsigned nparams, int line);
int sw_builtin_extension(SwiftParser *p, const char *name);
void sw_extension_functions(SwiftParser *p);
void sw_prepare_class_subscript(SwiftParser *p, SwFunc *m, char labels[][48]);
void sw_emit_class_subscript(SwiftParser *p, SwClass *cd, SwFunc *m, int line);
void sw_emit_class_callable(SwiftParser *p, SwClass *cd, SwFunc *f, char params[16][48], int ptypes[16], unsigned nparams, int line, int gen_idx);
void sw_class_functions(SwiftParser *p);
void sw_emit_value_callable(SwiftParser *p, const char *type_name, int type_id, SwFunc *f, char params[16][48], int ptypes[16], unsigned nparams, int line, int gen_idx);
void sw_struct_functions(SwiftParser *p);
void sw_enum_functions(SwiftParser *p);
SwActorInstance *sw_actor_reserve(SwiftParser *p, SwActor *ac, int line);
void sw_actor_reserve_receiver(SwiftParser *p, SwActor *ac, int line);
int sw_emit_scalar_actors(SwiftParser *p);
void sw_actor_discover_instances(SwiftParser *p);
void sw_actor_send_reply(SwiftParser *p, uint16_t token, uint16_t value, int line);
int sw_actor_collect_instances(SwiftParser *p, SwActorInstance **insts);
void sw_actor_dispatch_begin(SwiftParser *p);
void sw_actor_dispatch_generate(SwiftParser *p);
void sw_actor_dispatch_end(SwiftParser *p);
void sw_actor_main_begin(SwiftParser *p);
void sw_actor_finish_pending(SwiftParser *p);
void sw_actor_main_end(SwiftParser *p);

#endif /* CF_SWIFT_INTERNAL_H */
