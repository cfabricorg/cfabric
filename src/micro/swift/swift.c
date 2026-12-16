/* Swift -> CFabric IR, directly: the S1 Int subset plus S2 switch, enums,
 * optionals and flattened structs.
 *
 * No C emission and no VM: a function is a CFabric core, a local or parameter
 * is a flop slot (a struct uses one slot per flattened field), if/while/switch
 * are labels and branches, and calls are ordinary OP_CORE_CALL / OP_ARG nodes.
 * Int is 64-bit, matching swiftc, so checksums compare bit for bit.
 *
 * Optionals are a tag + payload pair of wires, so every Int remains valid.
 * Structs, tuples, optionals and payload enums are flattened value aggregates
 * across slots and call parameters/returns; function signatures are predeclared
 * in a first pass so calls can refer forward and mutually recursive functions
 * work. */
#include "frontend/frontend.h"
#include "cfabric_ir.h"
#include "ir/rt_caps.h"
#include "cf_str.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum { SW_EOF, SW_ID, SW_INT, SW_STR, SW_SYM } SwKind;

typedef struct {
    SwKind kind;
    char text[96];
    long long value;      /* integer value, or the character count for SW_STR */
    int interp;           /* SW_STR: chunk ends with '\(' / literal has '\(...)' */
    int raw_pos;          /* SW_STR with interp: source index of first content char */
    int line;
} SwToken;

typedef struct {
    const char *src;
    int pos, line;
    SwToken t;
} SwLexer;

typedef struct {
    int pos, line;
    SwToken t;
} SwSave;

#define SW_MAX_FIELDS 16
#define SW_MAX_WIRES 32
#define SW_MAX_TYPES 96
#define SW_MAX_STRUCTS 32
#define SW_MAX_ENUMS 32
#define SW_MAX_ENUM_CASES 32
#define SW_MAX_FUNCS 64
#define SW_MAX_GENERICS 16
#define SW_MAX_GEN_PARAMS 4
#define SW_MAX_GEN_INSTANCES 64
#define SW_MAX_GEN_TYPES 16
#define SW_MAX_GEN_TYPE_INST 64
#define SW_MAX_ASSOCS 4
#define SW_MAX_TYPEALIASES 4
#define SW_MAX_CONSTRAINTS 4
#define SW_MAX_CLASSES 16
#define SW_MAX_METHODS 16
#define SW_MAX_PROTOCOLS 8
#define SW_MAX_PROTO_METHODS 8
#define SW_MAX_ACTORS 4
#define SW_MAX_ACTOR_INSTANCES 4
#define SW_MAX_ACTOR_TOTAL 8
#define SW_MAX_PROTO_PROPS 8
#define SW_MAX_ARRAY 64
#define SW_MAX_STRING 64
#define SW_RETBUF_WORDS (SW_MAX_WIRES * 2)
#define SW_ACTOR_DEPTH 8
/* Eight async-let sites plus one synchronous wait can have nine 3-word
 * replies in flight; 32 words leaves room to post all of them before main
 * starts draining, so request backpressure cannot deadlock on a full reply. */
#define SW_REPLY_DEPTH 32
#define SW_MAX_PENDING 8
#define SW_ACTOR_STOP 0x7FFFFFFF
#define SW_MAX_VARS 128
#define SW_MAX_BREAK 16
#define SW_ARENA_WORDS 512
#define SW_MAX_GEN_EQS 8
/* S10a/S10b: immutable arena blocks for String/[Int] stored fields and enum
 * payloads. Dynamic allocation only reserves the live element count, so a
 * modest pool covers many field writes and copies within the bounded subset. */
#define SW_FIELD_ARENA_WORDS 16384
#define SW_TAG_CLASS_BASE  1
#define SW_TAG_STRUCT_BASE (SW_TAG_CLASS_BASE + SW_MAX_CLASSES)
#define SW_TAG_ENUM_BASE   (SW_TAG_STRUCT_BASE + SW_MAX_STRUCTS)

typedef enum {
    SW_T_INT, SW_T_BOOL, SW_T_ENUM, SW_T_OPTIONAL, SW_T_STRUCT, SW_T_CLASS,
    SW_T_PROTOCOL, SW_T_ACTOR, SW_T_ARRAY, SW_T_RANGE, SW_T_STRING,
    SW_T_PARAM, SW_T_ASSOC, SW_T_ASSOC_PARAM
} SwTKind;

enum { SW_TYPE_INT = 0, SW_TYPE_BOOL = 1, SW_TYPE_STRING = 2 };
#define SW_TYPE_NIL       (-1)
#define SW_TYPE_INVALID   (-2)
#define SW_TYPE_SOME      (-3)
#define SW_TYPE_DOT_NONE  (-4)
#define SW_TYPE_VOID      (-5)

typedef struct {
    SwTKind kind;
    int ref;       /* enum or struct id */
    int inner;     /* optional's inner type */
} SwType;

typedef struct {
    char name[48];
    int type;
    int is_let;
} SwField;

typedef struct {
    char name[48];
    int ntypes;
    char tnames[SW_MAX_GEN_PARAMS][48];
    int nparams;
    char pnames[16][48];
    int ptypes[16];
    int ret_type;
    unsigned inout_mask;
    int body_pos;
    int body_line;
    SwToken body_tok;
    int line;
    /* S8b: 0 free function, 1 struct method, 2 enum method, 3 class method. */
    int owner_kind;
    int owner_index;
    int method_index;
    int is_mutating;
    /* S8d: protocol constraints per type parameter. */
    int nconstraints[SW_MAX_GEN_PARAMS];
    int constraints[SW_MAX_GEN_PARAMS][SW_MAX_CONSTRAINTS];
    /* S11b: where equality constraints (T.Assoc == U or T == U). */
    int neq;
    int eq_lhs[SW_MAX_GEN_EQS];
    int eq_rhs[SW_MAX_GEN_EQS];
} SwGeneric;

typedef struct {
    char name[48];
    unsigned core;
    int nparams;
    char pnames[16][48];
    int ptypes[16];
    int ret_type;
    int flat_arity;
    int is_mutating;
    int has_default;
    /* S13b: generic protocol requirement/default without its own core until
     * instantiated, plus the generic default template index when present. */
    int default_gen_index;
    /* S8b: generic method template flag and index into p->generics. */
    int is_generic;
    int gen_index;
    int is_emitted;         /* S8c: generic-type instance method emitted */
    /* Bit i is set when parameter i is an `inout [Int]` borrow (S6d). */
    unsigned inout_mask;
    /* Actor methods keep the lexer position of their body `{` so the
     * dispatcher can replay the body once per actor instance. */
    int body_pos;
    int body_line;
    SwToken body_tok;
} SwFunc;

typedef struct {
    char name[48];
    int ftype;
    int is_let;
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
    int is_generic;
    int gen_index;
    int nouter;
    int sig_pos;
    int sig_line;
    SwToken sig_tok;
} SwGenMethod;

typedef struct {
    char name[48];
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
    int nmethods;
    SwGenMethod methods[SW_MAX_METHODS];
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
} SwGenericType;

typedef struct {
    char name[48];
    char display_name[64];
    int type_id;
    int nfields;
    int is_tuple;
    int total_nvals;
    int field_off[SW_MAX_FIELDS];
    SwField fields[SW_MAX_FIELDS];
    int nmethods;
    SwFunc methods[SW_MAX_METHODS];
    int nproto;
    int protos[SW_MAX_PROTOCOLS];
    /* S8c: set when this concrete type was monomorphized from a generic type. */
    int from_generic;
    int gen_tpl;
    int gen_types[SW_MAX_GEN_PARAMS];
    int naliases;
    char alias_names[SW_MAX_TYPEALIASES][48];
    int alias_types[SW_MAX_TYPEALIASES];
} SwStruct;

typedef struct {
    char name[48];
    long long value;
    int nfields;
    char field_names[SW_MAX_FIELDS][32];
    int field_types[SW_MAX_FIELDS];
    int field_off[SW_MAX_FIELDS];
    int total_nvals;
} SwEnumCase;

typedef struct {
    char name[48];
    int type_id;
    int ncases;
    int has_payload;
    int payload_nvals;
    SwEnumCase cases[SW_MAX_ENUM_CASES];
    int nmethods;
    SwFunc methods[SW_MAX_METHODS];
    int nproto;
    int protos[SW_MAX_PROTOCOLS];
    int from_generic;
    int gen_tpl;
    int gen_types[SW_MAX_GEN_PARAMS];
    int naliases;
    char alias_names[SW_MAX_TYPEALIASES][48];
    int alias_types[SW_MAX_TYPEALIASES];
} SwEnum;

typedef struct SwVar SwVar;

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
    int lv_mem;             /* lvalue is indirect class/struct memory */
    uint16_t lv_base;       /* memory lvalue base pointer wire */
    int lv_byte_off;        /* byte offset from lv_base */
    int is_borrow;          /* '&variable' argument: storage is not copied */
} SwVal;

struct SwVar {
    char name[48];
    int type;
    int n;
    int is_pending;
    int pending_id;
    int is_inout;           /* borrowed inout [Int] parameter of this core */
    unsigned slots[SW_MAX_WIRES];
};

typedef struct {
    char name[48];
    int type_id;
    int nfields;
    int total_nvals;
    int field_off[SW_MAX_FIELDS];
    SwField fields[SW_MAX_FIELDS];
    int has_init;
    SwFunc init;
    int nmethods;
    SwFunc methods[SW_MAX_METHODS];
    int nproto;
    int protos[SW_MAX_PROTOCOLS];
    int from_generic;
    int gen_tpl;
    int gen_types[SW_MAX_GEN_PARAMS];
    int naliases;
    char alias_names[SW_MAX_TYPEALIASES][48];
    int alias_types[SW_MAX_TYPEALIASES];
} SwClass;

typedef struct {
    char name[48];
    int type;
    int is_settable;
} SwProtoProp;

typedef struct {
    char name[48];
    int type_id;
    int nmethods;
    SwFunc methods[SW_MAX_PROTO_METHODS];
    int nprops;
    SwProtoProp props[SW_MAX_PROTO_PROPS];
    int nassocs;
    char assoc_names[SW_MAX_ASSOCS][48];
    int assoc_proto[SW_MAX_ASSOCS];
} SwProtocol;

typedef struct {
    uint32_t mbox_off;
    int state_slots[SW_MAX_WIRES];
    uint32_t handler_label;
    uint32_t method_labels[SW_MAX_METHODS + 1];
} SwActorInstance;

typedef struct {
    char name[48];
    int type_id;
    int nfields;
    int total_nvals;
    int field_off[SW_MAX_FIELDS];
    SwField fields[SW_MAX_FIELDS];
    int has_init;
    SwFunc init;
    int nmethods;
    SwFunc methods[SW_MAX_METHODS];
    int ninstances;
    int next_construct;
    SwActorInstance inst[SW_MAX_ACTOR_INSTANCES];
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

typedef struct {
    SwLexer lex;
    IPCore *core;
    SwVar vars[SW_MAX_VARS];
    unsigned var_count;
    SwFunc funcs[SW_MAX_FUNCS];
    unsigned func_count;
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
    int type_count;
    SwType types[SW_MAX_TYPES];
    int struct_count;
    SwStruct structs[SW_MAX_STRUCTS];
    int enum_count;
    SwEnum enums[SW_MAX_ENUMS];
    int class_count;
    SwClass classes[SW_MAX_CLASSES];
    int protocol_count;
    SwProtocol protocols[SW_MAX_PROTOCOLS];
    int actor_count;
    SwActor actors[SW_MAX_ACTORS];
    int actor_dispatch_core;
    int actor_reply_ready;
    uint32_t actor_reply_off;
    int actor_tid_ready;
    uint32_t actor_tid_off;
    uint32_t actor_loop_label;
    uint32_t actor_done_label;
    int in_top_level;
    int loop_depth;
    int in_actor_method;
    int in_mutating_method;
    int mut_self_n;
    unsigned actor_ret_slot;
    uint32_t actor_ret_label;
    unsigned actor_scratch_slot;
    IPCore *actor_scratch_core;
    unsigned actor_token_slot;
    int pending_count;
    int array_site_count;
    int string_site_count;
    unsigned pending_token_slot[SW_MAX_PENDING];
    unsigned pending_ready_slot[SW_MAX_PENDING];
    unsigned pending_result_slot[SW_MAX_PENDING];
    /* Out-parameters of sw_parse_signature for the signature just parsed.
     * Only free functions allow `inout`; other declaration sites leave
     * inout_allowed clear and reject the keyword with a diagnostic. */
    unsigned sig_inout_mask;
    int inout_allowed;
    /* S6f: count flop slots of the current function's inout [Int] parameters,
     * in parameter order, written back after the nominal return words. */
    unsigned inout_count_slots[16];
    int ninout_count;
    int cap_cores[CF_RT_CAP_COUNT];
    int arena_ready;
    uint32_t arena_off;
    int field_arena_ready;
    uint32_t field_arena_off;
    uint32_t break_labels[SW_MAX_BREAK];
    int break_depth;
    int cur_ret_type;
    int in_value_method;
    int retbuf_ready;
    uint32_t retbuf_off;
    const char *path;
} SwiftParser;

static uint16_t sw_node(uint8_t op, uint8_t flags, uint8_t aux,
                        uint16_t a, uint16_t b, uint16_t c, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES)
        cf_die(0, "swift: netlist node limit exceeded");
    return cf_ir_append(op, flags, aux, a, b, c, imm);
}

static uint16_t sw_const(int64_t value) {
    return sw_node(OP_CONST, FLAG_PURE | (value >= 0 ? FLAG_NONNEG : 0), 0,
                   WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(value));
}

static void sw_ensure_retbuf(SwiftParser *p) {
    if (p->retbuf_ready) return;
    g_cf.data_used = (g_cf.data_used + 7u) & ~7u;
    uint32_t size = SW_RETBUF_WORDS * 8u;
    if (g_cf.global_count == MAX_GLOBALS || size > DATA_ARENA_SIZE - g_cf.data_used)
        cf_die(0, "swift: return buffer exceeds the data arena");
    uint32_t off = g_cf.data_used;
    GlobalVar *g = &g_cf.globals[g_cf.global_count++];
    *g = (GlobalVar){.type = (CType){.base = TY_I64}, .data_off = off,
                     .byte_size = size, .is_static = true, .alignment = 8,
                     .has_init = true};
    snprintf(g->name, sizeof(g->name), "__cf_swift_retbuf");
    g_cf.data_used += size;
    p->retbuf_off = off;
    p->retbuf_ready = 1;
}

static int sw_type_nvals(SwiftParser *p, int type);
static int sw_type_tag(SwiftParser *p, int type);

static uint16_t sw_retbuf_addr(SwiftParser *p) {
    sw_ensure_retbuf(p);
    return sw_node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                   WIRE_NONE, (int32_t)p->retbuf_off);
}

static void sw_ensure_arena(SwiftParser *p) {
    if (p->arena_ready) return;
    g_cf.data_used = (g_cf.data_used + 7u) & ~7u;
    uint32_t size = 8u + (uint32_t)SW_ARENA_WORDS * 8u;
    if (g_cf.global_count == MAX_GLOBALS || size > DATA_ARENA_SIZE - g_cf.data_used)
        cf_die(0, "swift: object arena exceeds the data arena");
    uint32_t off = g_cf.data_used;
    GlobalVar *g = &g_cf.globals[g_cf.global_count++];
    *g = (GlobalVar){.type = (CType){.base = TY_I64}, .data_off = off,
                     .byte_size = size, .is_static = true, .alignment = 8,
                     .has_init = true};
    snprintf(g->name, sizeof(g->name), "__cf_swift_arena");
    g_cf.data_used += size;
    p->arena_off = off;
    p->arena_ready = 1;
}

static uint8_t sw_mem_aux_i64(void) {
    return (uint8_t)(MEM_AUX(MEM_I64, 0) | MEM_AUX_VOLATILE);
}

static uint16_t sw_alloc_words(SwiftParser *p, int words, const char *what, int line) {
    sw_ensure_arena(p);
    if (words < 1) words = 1;
    if (words > SW_ARENA_WORDS)
        cf_die(line, "swift: %s is larger than the object arena", what);
    uint8_t aux = sw_mem_aux_i64();
    uint16_t counter = sw_node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE,
                               WIRE_NONE, WIRE_NONE, (int32_t)p->arena_off);
    uint16_t used = sw_node(OP_MEM_LD, FLAG_PURE, aux, counter, WIRE_NONE,
                            WIRE_NONE, 0);
    uint16_t next = sw_node(OP_ADD_IMM, FLAG_PURE, 0, used, WIRE_NONE,
                            WIRE_NONE, words * 8);
    sw_node(OP_MEM_ST, 0, aux, counter, WIRE_NONE, next, 0);
    uint16_t region = sw_node(OP_ADD_IMM, FLAG_PURE, 0, counter, WIRE_NONE,
                              WIRE_NONE, 8);
    uint16_t obj = sw_node(OP_ADD, FLAG_PURE, 0, region, used, WIRE_NONE, 0);
    for (int j = 0; j < words; j++)
        sw_node(OP_MEM_ST, 0, aux, obj, WIRE_NONE, sw_const(0), j * 8);
    return obj;
}

static uint32_t sw_global_alloc(SwiftParser *p, const char *name, uint32_t size,
                                uint32_t align, CType type);

static uint32_t sw_array_alloc_site(SwiftParser *p, int capacity,
                                    const char *what, int line) {
    if (capacity < 1 || capacity > SW_MAX_ARRAY)
        cf_die(line, "swift: %s exceeds the %d-element array limit", what,
               SW_MAX_ARRAY);
    char name[64];
    snprintf(name, sizeof(name), "__cf_swift_array_%d", p->array_site_count++);
    return sw_global_alloc(p, name, (uint32_t)capacity * 8u, 8,
                           (CType){.base = TY_I64});
}

static uint16_t sw_array_elem_addr(SwiftParser *p, uint16_t base,
                                   uint16_t index, int line) {
    (void)p;
    (void)line;
    uint16_t bytes = sw_node(OP_SHL_IMM, FLAG_PURE, 3, index, WIRE_NONE,
                             WIRE_NONE, 0);
    cf_ir_set_node_bits(bytes, 64, true);
    uint16_t addr = sw_node(OP_ADD, FLAG_PURE, 0, base, bytes, WIRE_NONE, 0);
    cf_ir_set_node_bits(addr, 64, true);
    return addr;
}

static void sw_array_copy(SwiftParser *p, uint16_t dest, uint16_t src,
                          int capacity, int line) {
    (void)p;
    (void)line;
    uint8_t aux = sw_mem_aux_i64();
    for (int i = 0; i < capacity; i++) {
        uint16_t word = sw_node(OP_MEM_LD, FLAG_PURE, aux, src, WIRE_NONE,
                                WIRE_NONE, i * 8);
        sw_node(OP_MEM_ST, 0, aux, dest, WIRE_NONE, word, i * 8);
    }
}

static int sw_const_eval(uint16_t wire, long long *out, int depth) {
    if (wire == WIRE_NONE || depth > 8) return 0;
    Node *n = &g_cf.nodes[wire];
    if (n->op == OP_CONST) {
        *out = g_cf.consts[n->imm];
        return 1;
    }
    long long a, b;
    if (n->op == OP_ADD && sw_const_eval(n->in0, &a, depth + 1) &&
        sw_const_eval(n->in1, &b, depth + 1)) {
        *out = a + b;
        return 1;
    }
    if (n->op == OP_SUB && sw_const_eval(n->in0, &a, depth + 1) &&
        sw_const_eval(n->in1, &b, depth + 1)) {
        *out = a - b;
        return 1;
    }
    if (n->op == OP_MUL && sw_const_eval(n->in0, &a, depth + 1) &&
        sw_const_eval(n->in1, &b, depth + 1)) {
        *out = a * b;
        return 1;
    }
    if (n->op == OP_SHL_IMM && sw_const_eval(n->in0, &a, depth + 1)) {
        *out = a << (n->aux & 0x3F);
        return 1;
    }
    return 0;
}

static void sw_array_check_index(SwiftParser *p, int capacity, SwVal index,
                                 int line) {
    (void)p;
    if (capacity <= 0) return;
    long long value;
    if (!sw_const_eval(index.w[0], &value, 0)) return;
    if (value < 0 || value >= capacity)
        cf_die(line,
               "swift: constant array index %lld is out of bounds for capacity %d",
               value, capacity);
}

static uint16_t sw_alloc_object(SwiftParser *p, SwClass *cd, int line) {
    return sw_alloc_words(p, cd->total_nvals, cd->name, line);
}

static void sw_write_slot(unsigned slot, uint16_t value);

/* `borrowed` lists the caller variables passed as inout [Int] parameters, in
 * parameter order. The callee returns its nominal words first, then one live
 * count per inout parameter, so the caller writes those counts back into its
 * own count slots (S6f). */
static SwVal sw_call_flat(SwiftParser *p, unsigned core, const uint16_t *flat,
                          unsigned nf, int ret_type, SwVar **borrowed,
                          unsigned nborrow, int line) {
    if (nf > MAX_CALL_ARGS) cf_die(line, "swift: too many flattened arguments");
    for (unsigned i = 0; i < nf; i++) {
        uint16_t arg = sw_node(OP_ARG, 0, (uint8_t)i, flat[i], WIRE_NONE,
                               WIRE_NONE, 8);
        g_cf.nodes[arg].next = UINT16_MAX;
    }
    uint16_t call = sw_node(OP_CORE_CALL, 0, (uint8_t)nf, WIRE_NONE,
                            WIRE_NONE, WIRE_NONE, (int32_t)core);
    p->core->has_calls = true;
    SwVal r;
    memset(&r, 0, sizeof(r));
    r.type = ret_type;
    int nret = sw_type_nvals(p, ret_type);
    if (nret > 1 || nborrow > 0) {
        r.n = nret;
        sw_ensure_retbuf(p);
        uint8_t aux = sw_mem_aux_i64();
        for (int i = 0; i < nret; i++)
            r.w[i] = sw_node(OP_MEM_LD, FLAG_PURE, aux, call, WIRE_NONE,
                             WIRE_NONE, (int32_t)(i * 8));
        for (unsigned k = 0; k < nborrow; k++) {
            uint16_t count = sw_node(OP_MEM_LD, FLAG_PURE, aux, call,
                                     WIRE_NONE, WIRE_NONE,
                                     (int32_t)((nret + (int)k) * 8));
            sw_write_slot(borrowed[k]->slots[1], count);
        }
    } else {
        r.n = 1;
        r.w[0] = call;
    }
    return r;
}

static uint16_t sw_call_raw(SwiftParser *p, unsigned core, const uint16_t *flat,
                            unsigned nf, int line) {
    if (nf > MAX_CALL_ARGS) cf_die(line, "swift: too many flattened arguments");
    for (unsigned i = 0; i < nf; i++) {
        uint16_t arg = sw_node(OP_ARG, 0, (uint8_t)i, flat[i], WIRE_NONE,
                               WIRE_NONE, 8);
        g_cf.nodes[arg].next = UINT16_MAX;
    }
    uint16_t call = sw_node(OP_CORE_CALL, 0, (uint8_t)nf, WIRE_NONE,
                            WIRE_NONE, WIRE_NONE, (int32_t)core);
    p->core->has_calls = true;
    return call;
}

static unsigned sw_new_slot(IPCore *core);
static uint16_t sw_read_slot(unsigned slot);
static void sw_write_slot(unsigned slot, uint16_t value);
static void sw_array_copy_dynamic(SwiftParser *p, uint16_t dest, uint16_t src,
                                  uint16_t count, int line);
static void sw_array_store(SwiftParser *p, SwVar *v, SwVal value, int line);
static void sw_string_store(SwiftParser *p, SwVar *v, SwVal value, int line);
static uint32_t sw_string_alloc_site(SwiftParser *p, int capacity,
                                     const char *what, int line);

static uint16_t sw_glob_addr(uint32_t off) {
    return sw_node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                   WIRE_NONE, (int32_t)off);
}

static uint32_t sw_global_alloc(SwiftParser *p, const char *name, uint32_t size,
                                uint32_t align, CType type) {
    (void)p;
    if (align < 4) align = 4;
    g_cf.data_used = (g_cf.data_used + align - 1u) & ~(align - 1u);
    if (g_cf.global_count == MAX_GLOBALS || size > DATA_ARENA_SIZE - g_cf.data_used)
        cf_die(0, "swift: actor globals exceed the data arena");
    uint32_t off = g_cf.data_used;
    GlobalVar *g = &g_cf.globals[g_cf.global_count++];
    *g = (GlobalVar){.type = type, .data_off = off, .byte_size = size,
                     .is_static = true, .alignment = align, .has_init = true};
    snprintf(g->name, sizeof(g->name), "%s", name);
    g_cf.data_used += size;
    return off;
}

static uint32_t sw_actor_mailbox_alloc(SwiftParser *p, const char *name,
                                       uint32_t depth) {
    uint32_t size = (4u + depth) * 4u;
    char gname[96];
    snprintf(gname, sizeof(gname), "__cf_sw_actor_%s", name);
    return sw_global_alloc(p, gname, size, 4, (CType){.base = TY_U32});
}

static uint32_t sw_actor_reply_off(SwiftParser *p) {
    if (!p->actor_reply_ready) {
        p->actor_reply_off = sw_actor_mailbox_alloc(p, "reply", SW_REPLY_DEPTH);
        p->actor_reply_ready = 1;
    }
    return p->actor_reply_off;
}

static uint32_t sw_actor_tid_off(SwiftParser *p) {
    if (!p->actor_tid_ready) {
        p->actor_tid_off = sw_global_alloc(p, "__cf_sw_actor_tid", 8, 8,
                                           (CType){.base = TY_U64});
        p->actor_tid_ready = 1;
    }
    return p->actor_tid_off;
}

static int sw_cap_core(SwiftParser *p, CfRtCap cap) {
    if (p->cap_cores[cap] >= 0) return p->cap_cores[cap];
    CType ret;
    CType params[CF_RT_MAX_PARAMS];
    uint8_t nparams = 0;
    if (!cf_rt_cap_signature(cap, &ret, params, &nparams))
        cf_die(0, "swift: runtime capability '%s' has no signature",
               cf_rt_cap_name(cap));
    if (g_cf.core_count >= MAX_CORES)
        cf_die(0, "swift: too many functions for a runtime capability");
    int cid = (int)g_cf.core_count++;
    IPCore *c = &g_cf.cores[cid];
    cf_reset_core(c);
    snprintf(c->name, sizeof(c->name), "%s", cf_rt_cap_name(cap));
    c->ret_type = ret;
    c->num_params = nparams;
    c->param_offset = cf_reserve_param_types(nparams);
    for (uint8_t i = 0; i < nparams; i++)
        g_cf.param_types[c->param_offset + i] = params[i];
    static const char *const arg_names[CF_RT_MAX_PARAMS] = { "a0", "a1", "a2", "a3" };
    CfStr names[CF_RT_MAX_PARAMS];
    for (uint8_t i = 0; i < nparams; i++) names[i] = cf_str_cstr(arg_names[i]);
    c->body_param_offset = cf_save_body_params(names, nparams);
    c->is_defined = 1;
    c->state = CF_CORE_SYNTHESIZED;
    c->is_static = 1;
    c->no_inline = cf_rt_cap_kind(cap) == CF_RT_KIND_PORT;
    for (uint8_t i = 0; i < nparams; i++) {
        cf_flop_count(c, 0);
        (void)cf_add_core_slot(c, (FlopSlot){0});
    }
    c->start_node = g_cf.node_count;
    cf_rt_cap_emit(c, cap);
    c->end_node = g_cf.node_count;
    p->cap_cores[cap] = cid;
    return cid;
}

static uint16_t sw_cap_call(SwiftParser *p, CfRtCap cap, const uint16_t *args,
                            unsigned nargs, int line) {
    int cid = p->cap_cores[cap];
    if (cid < 0) cf_die(line, "internal: Swift runtime capability '%s' was not prepared",
                        cf_rt_cap_name(cap));
    SwVal r = sw_call_flat(p, (unsigned)cid, args, nargs, 0, NULL, 0, line);
    return r.w[0];
}

static void sw_actor_wait_ready(SwiftParser *p, uint32_t mbox_off, int line);

static uint16_t sw_actor_norm(uint16_t value, uint8_t bits, bool uns) {
    if (value != WIRE_NONE) cf_ir_set_node_bits(value, bits, uns);
    return value;
}

static void sw_actor_send_word(SwiftParser *p, uint32_t mbox_off,
                               uint16_t value, int line) {
    uint32_t again = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)again);
    uint16_t word = sw_actor_norm(value, 32, true);
    uint16_t args[2] = { sw_glob_addr(mbox_off), word };
    uint16_t sent = sw_cap_call(p, CF_RT_CAP_ACTOR_SEND, args, 2, line);
    sw_node(OP_BRZ, 0, 0, sent, WIRE_NONE, WIRE_NONE, (int32_t)again);
}

static uint16_t sw_actor_recv_word(SwiftParser *p, uint32_t mbox_off, int line) {
    sw_actor_wait_ready(p, mbox_off, line);
    uint16_t args[1] = { sw_glob_addr(mbox_off) };
    return sw_cap_call(p, CF_RT_CAP_ACTOR_RECV, args, 1, line);
}

static void sw_actor_wait_ready(SwiftParser *p, uint32_t mbox_off, int line) {
    uint32_t again = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)again);
    uint16_t args[1] = { sw_glob_addr(mbox_off) };
    uint16_t ready = sw_cap_call(p, CF_RT_CAP_ACTOR_READY, args, 1, line);
    sw_node(OP_BRZ, 0, 0, ready, WIRE_NONE, WIRE_NONE, (int32_t)again);
}

static uint16_t sw_actor_low32(uint16_t wire) {
    uint16_t norm = sw_actor_norm(wire, 64, false);
    uint16_t w = sw_node(OP_AND, FLAG_PURE, 0, norm, sw_const(0xFFFFFFFFLL),
                         WIRE_NONE, 0);
    cf_ir_set_node_bits(w, 64, true);
    return w;
}

static uint16_t sw_actor_high32(uint16_t wire) {
    uint16_t norm = sw_actor_norm(wire, 64, false);
    uint16_t w = sw_node(OP_LSR_IMM, FLAG_PURE, 32, norm, WIRE_NONE,
                         WIRE_NONE, 0);
    cf_ir_set_node_bits(w, 64, true);
    return w;
}

static void sw_actor_send_int(SwiftParser *p, uint32_t mbox_off,
                              uint16_t value, int line) {
    sw_actor_send_word(p, mbox_off, sw_actor_low32(value), line);
    sw_actor_send_word(p, mbox_off, sw_actor_high32(value), line);
}

static unsigned sw_actor_scratch(SwiftParser *p) {
    if (p->actor_scratch_core != p->core) {
        p->actor_scratch_slot = sw_new_slot(p->core);
        p->actor_scratch_core = p->core;
    }
    return p->actor_scratch_slot;
}

static uint16_t sw_actor_recv_int(SwiftParser *p, uint32_t mbox_off, int line) {
    uint32_t start = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)start);
    uint16_t lo = sw_actor_recv_word(p, mbox_off, line);
    unsigned lo_slot = sw_actor_scratch(p);
    sw_write_slot(lo_slot, lo);
    uint32_t split = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)split);
    uint16_t hi = sw_actor_recv_word(p, mbox_off, line);
    uint16_t norm_hi = sw_actor_norm(hi, 64, true);
    uint16_t saved_lo = sw_read_slot(lo_slot);
    uint16_t shifted = sw_node(OP_SHL_IMM, FLAG_PURE, 32, norm_hi, WIRE_NONE,
                               WIRE_NONE, 0);
    cf_ir_set_node_bits(shifted, 64, true);
    uint16_t out = sw_node(OP_OR, FLAG_PURE, 0, sw_actor_low32(saved_lo), shifted,
                           WIRE_NONE, 0);
    cf_ir_set_node_bits(out, 64, false);
    return out;
}

/* S5d actor protocol: a request is method, token, low/high args..., and a
 * reply is token, low/high result. Tokens are unique per request; the main
 * kernel keeps an eight-entry pending table so replies may arrive and be
 * awaited out of order. */
static uint16_t sw_actor_next_token(SwiftParser *p) {
    unsigned slot = p->actor_token_slot;
    uint16_t cur = sw_actor_norm(sw_read_slot(slot), 64, false);
    uint16_t next = sw_node(OP_ADD, FLAG_PURE, 0, cur, sw_const(1),
                            WIRE_NONE, 0);
    next = sw_actor_norm(next, 64, true);
    sw_write_slot(slot, next);
    return sw_actor_low32(next);
}

static void sw_actor_send_request(SwiftParser *p, uint32_t mbox_off,
                                  int method_id, uint16_t token,
                                  const uint16_t *flat, unsigned nargs,
                                  int line) {
    sw_actor_send_word(p, mbox_off, sw_const(method_id), line);
    sw_actor_send_word(p, mbox_off, token, line);
    for (unsigned i = 0; i < nargs; i++)
        sw_actor_send_int(p, mbox_off, flat[i], line);
}

static uint16_t sw_actor_recv_token(SwiftParser *p, uint32_t mbox_off, int line) {
    uint16_t tok = sw_actor_recv_word(p, mbox_off, line);
    return sw_actor_norm(tok, 64, true);
}

static void sw_actor_store_reply(SwiftParser *p, uint16_t token, uint16_t value) {
    for (int i = 0; i < p->pending_count; i++) {
        uint16_t slot_tok = sw_read_slot(p->pending_token_slot[i]);
        uint16_t eq = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                              token, slot_tok, WIRE_NONE, 0);
        uint16_t old_result = sw_read_slot(p->pending_result_slot[i]);
        uint16_t new_result = sw_node(OP_MUX, FLAG_PURE, 0, value, old_result,
                                      eq, 0);
        sw_write_slot(p->pending_result_slot[i], new_result);
        uint16_t old_ready = sw_read_slot(p->pending_ready_slot[i]);
        uint16_t new_ready = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(1),
                                     old_ready, eq, 0);
        sw_write_slot(p->pending_ready_slot[i], new_ready);
    }
}

static uint16_t sw_actor_await_token(SwiftParser *p, uint16_t want_token, int line) {
    unsigned result_slot = sw_new_slot(p->core);
    sw_write_slot(result_slot, sw_const(0));
    uint32_t again = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)again);
    uint16_t tok = sw_actor_recv_token(p, sw_actor_reply_off(p), line);
    uint16_t val = sw_actor_recv_int(p, sw_actor_reply_off(p), line);
    sw_actor_store_reply(p, tok, val);
    uint16_t neq = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                           tok, want_token, WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, neq, WIRE_NONE, WIRE_NONE, (int32_t)again);
    sw_write_slot(result_slot, val);
    return sw_read_slot(result_slot);
}

static void sw_actor_wait_slot_if_pending(SwiftParser *p, int sid, int line) {
    uint32_t skip = cf_new_label(line);
    uint16_t tok = sw_read_slot(p->pending_token_slot[sid]);
    uint16_t has_tok = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                               tok, sw_const(0), WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, has_tok, WIRE_NONE, WIRE_NONE, (int32_t)skip);
    uint16_t ready = sw_read_slot(p->pending_ready_slot[sid]);
    uint16_t done = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                            ready, sw_const(0), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, done, WIRE_NONE, WIRE_NONE, (int32_t)skip);
    (void)sw_actor_await_token(p, tok, line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)skip);
}

static SwVal sw_actor_await_pending(SwiftParser *p, SwVar *v, int line) {
    if (v->pending_id < 0 || v->pending_id >= p->pending_count)
        cf_die(line, "swift: malformed async let value");
    int sid = v->pending_id;
    uint32_t skip = cf_new_label(line);
    uint16_t ready = sw_read_slot(p->pending_ready_slot[sid]);
    uint16_t is_ready = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                ready, sw_const(0), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, is_ready, WIRE_NONE, WIRE_NONE, (int32_t)skip);
    uint16_t tok = sw_read_slot(p->pending_token_slot[sid]);
    (void)sw_actor_await_token(p, tok, line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)skip);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_INT;
    out.n = 1;
    out.w[0] = sw_read_slot(p->pending_result_slot[sid]);
    return out;
}

static int sw_extern_id(SwiftParser *p, const char *name, CType ret,
                        uint8_t nparams, const CType *params) {
    (void)p;
    for (unsigned i = 0; i < g_cf.extern_count; i++)
        if (!strcmp(g_cf.externs[i].name, name)) return (int)i;
    if (g_cf.extern_count == MAX_EXTERNS)
        cf_die(0, "swift: too many native symbols");
    unsigned id = g_cf.extern_count++;
    ExternFn *e = &g_cf.externs[id];
    memset(e, 0, sizeof(*e));
    e->ret_type = ret;
    e->num_params = nparams;
    e->param_offset = cf_reserve_param_types(nparams);
    for (uint8_t i = 0; i < nparams; i++)
        g_cf.param_types[e->param_offset + i] = params[i];
    cf_str_terminate(e->name, cf_str_cstr(name));
    return (int)id;
}

static uint16_t sw_extern_call(SwiftParser *p, const char *name, CType ret,
                               const uint16_t *args, uint8_t nparams,
                               const CType *ptypes, int line) {
    int eid = sw_extern_id(p, name, ret, nparams, ptypes);
    for (uint8_t i = 0; i < nparams; i++) {
        uint16_t an = sw_node(OP_ARG, 0, i, args[i], WIRE_NONE,
                              WIRE_NONE, 8);
        g_cf.nodes[an].next = UINT16_MAX;
    }
    uint16_t call = sw_node(OP_EXTERN_CALL, 0, nparams, WIRE_NONE,
                            WIRE_NONE, WIRE_NONE, eid);
    g_cf.nodes[call].next = 0;
    p->core->has_calls = true;
    (void)line;
    return call;
}

static unsigned sw_new_slot(IPCore *core) {
    if (core->num_locals >= MAX_LOCALS)
        cf_die(0, "swift: too many local slots in one function");
    cf_flop_count(core, 0);
    return cf_add_core_slot(core, (FlopSlot){0});
}

static uint16_t sw_read_slot(unsigned slot) {
    return sw_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                   (int32_t)slot);
}

static void sw_write_slot(unsigned slot, uint16_t value) {
    sw_node(OP_FFLOP_WR, 0, 0, value, WIRE_NONE, WIRE_NONE, (int32_t)slot);
}

/* --- types --------------------------------------------------------------- */

static int sw_type_intern(SwiftParser *p, SwTKind kind, int ref, int inner) {
    for (int i = 0; i < p->type_count; i++)
        if (p->types[i].kind == kind && p->types[i].ref == ref &&
            p->types[i].inner == inner)
            return i;
    if (p->type_count == SW_MAX_TYPES)
        cf_die(0, "swift: too many types");
    int id = p->type_count++;
    p->types[id] = (SwType){kind, ref, inner};
    return id;
}

static int sw_type_lookup(SwiftParser *p, const char *name, int line) {
    if (!strcmp(name, "Int")) return SW_TYPE_INT;
    if (!strcmp(name, "Bool")) return SW_TYPE_BOOL;
    if (!strcmp(name, "String")) return SW_TYPE_STRING;
    for (int i = 0; i < p->enum_count; i++)
        if (!strcmp(p->enums[i].name, name)) return p->enums[i].type_id;
    for (int i = 0; i < p->struct_count; i++)
        if (!strcmp(p->structs[i].name, name)) return p->structs[i].type_id;
    for (int i = 0; i < p->class_count; i++)
        if (!strcmp(p->classes[i].name, name)) return p->classes[i].type_id;
    for (int i = 0; i < p->protocol_count; i++)
        if (!strcmp(p->protocols[i].name, name)) return p->protocols[i].type_id;
    for (int i = 0; i < p->actor_count; i++)
        if (!strcmp(p->actors[i].name, name)) return p->actors[i].type_id;
    cf_die(line, "swift: unknown type '%s'", name);
    return 0;
}

static int sw_type_nvals(SwiftParser *p, int type) {
    if (type < 0) return 1;
    SwType *t = &p->types[type];
    if (t->kind == SW_T_PARAM || t->kind == SW_T_ASSOC ||
        t->kind == SW_T_ASSOC_PARAM)
        return 1;
    if (t->kind == SW_T_STRUCT) return p->structs[t->ref].total_nvals;
    if (t->kind == SW_T_OPTIONAL) return 1 + sw_type_nvals(p, t->inner);
    if (t->kind == SW_T_PROTOCOL) return 2;
    if (t->kind == SW_T_ENUM) {
        SwEnum *en = &p->enums[t->ref];
        return en->has_payload ? 1 + en->payload_nvals : 1;
    }
    if (t->kind == SW_T_ARRAY || t->kind == SW_T_RANGE) return 2;
    if (t->kind == SW_T_STRING) return 2;
    return 1;
}

static int sw_is_struct(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_STRUCT;
}

static int sw_is_class(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_CLASS;
}

static int sw_is_protocol(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_PROTOCOL;
}

static int sw_is_bool(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_BOOL;
}

static int sw_is_optional(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_OPTIONAL;
}

static int sw_is_enum(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_ENUM;
}

static int sw_is_actor(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_ACTOR;
}

static int sw_is_array(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_ARRAY;
}

static int sw_is_range(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_RANGE;
}

static int sw_is_string(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_STRING;
}

/* S10b: generic type arguments inferred from array literals use the bare
 * [Int] type so field/method substitutions accept any bounded count. */
static int sw_generic_infer_actual(SwiftParser *p, int actual) {
    if (sw_is_array(p, actual))
        return sw_type_intern(p, SW_T_ARRAY, p->types[actual].ref, 0);
    return actual;
}

static void sw_ensure_field_arena(SwiftParser *p) {
    if (p->field_arena_ready) return;
    uint32_t size = 8u + (uint32_t)SW_FIELD_ARENA_WORDS * 8u;
    uint32_t off = sw_global_alloc(p, "__cf_swift_field_arena", size, 8,
                                   (CType){.base = TY_I64});
    p->field_arena_off = off;
    p->field_arena_ready = 1;
}

static SwVal sw_convert(SwiftParser *p, SwVal v, int want, int line);

/* S12: walk any chain of optionals down to a String or [Int] leaf. The
 * flattened value is [tag0, tag1, ..., pointer, count], so a chain with d
 * optional levels has d tag wires followed by the two aggregate wires. */
static int sw_optional_aggregate_leaf(SwiftParser *p, int type) {
    int t = type;
    int depth = 0;
    while (t >= 0 && sw_is_optional(p, t)) {
        depth++;
        t = p->types[t].inner;
    }
    if (depth == 0) return -1;
    if (sw_is_string(p, t) || sw_is_array(p, t)) return t;
    return -1;
}

/* All optional tags on the live path are true; used to mask pointer/count
 * payload copies for arbitrary optional nesting. */
static uint16_t sw_optional_safe_count_wires(SwiftParser *p, int type,
                                               SwVal value, int line) {
    int n = sw_type_nvals(p, type);
    int tags = n - 2;
    if (tags < 1 || value.n != n)
        cf_die(line, "swift: optional aggregate has the wrong shape");
    uint16_t active = sw_const(1);
    for (int i = 0; i < tags; i++)
        active = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, active,
                         value.w[i], WIRE_NONE, 0);
    return sw_node(OP_MUX, FLAG_PURE, 0, value.w[n - 1], sw_const(0),
                   active, 0);
}

static uint16_t sw_optional_safe_count_slots(SwiftParser *p, int type,
                                               SwVar *v, int line) {
    int n = sw_type_nvals(p, type);
    int tags = n - 2;
    if (tags < 1 || v->n != n)
        cf_die(line, "swift: optional aggregate variable has the wrong shape");
    uint16_t active = sw_const(1);
    for (int i = 0; i < tags; i++)
        active = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, active,
                         sw_read_slot(v->slots[i]), WIRE_NONE, 0);
    return sw_node(OP_MUX, FLAG_PURE, 0, sw_read_slot(v->slots[n - 1]),
                   sw_const(0), active, 0);
}

/* S11a: materialize a String/[Int] payload pair (or an optional payload) into
 * an immutable field-arena block. */
static SwVal sw_materialize_field_payload(SwiftParser *p, SwVal value, int type,
                                          int line) {
    if (value.n != 2) cf_die(line, "swift: aggregate field has the wrong shape");
    sw_ensure_field_arena(p);
    uint8_t aux = sw_mem_aux_i64();
    uint16_t counter = sw_glob_addr(p->field_arena_off);
    uint16_t used = sw_node(OP_MEM_LD, FLAG_PURE, aux, counter, WIRE_NONE,
                            WIRE_NONE, 0);
    uint16_t count = value.w[1];
    uint16_t bytes = sw_node(OP_SHL_IMM, FLAG_PURE, 3, count, WIRE_NONE,
                             WIRE_NONE, 0);
    cf_ir_set_node_bits(bytes, 64, true);
    uint16_t next = sw_node(OP_ADD, FLAG_PURE, 0, used, bytes, WIRE_NONE, 0);
    sw_node(OP_MEM_ST, 0, aux, counter, WIRE_NONE, next, 0);
    uint16_t region = sw_node(OP_ADD_IMM, FLAG_PURE, 0, counter, WIRE_NONE,
                              WIRE_NONE, 8);
    uint16_t dst = sw_node(OP_ADD, FLAG_PURE, 0, region, used, WIRE_NONE, 0);
    sw_array_copy_dynamic(p, dst, value.w[0], count, line);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = type;
    out.n = 2;
    out.w[0] = dst;
    out.w[1] = count;
    return out;
}

/* S10a/S10b/S11a: aggregate field values live in immutable arena blocks. Every
 * construction/assignment into a String/array field (or an optional holding
 * one) materializes a fresh block holding only the live count, so copied
 * structs/enums can share the block safely until a field write replaces the
 * pointer. */
static SwVal sw_copy_aggregate_field(SwiftParser *p, SwVal value, int type,
                                     int line) {
    if (sw_is_string(p, type) || sw_is_array(p, type))
        return sw_materialize_field_payload(p, value, type, line);
    int leaf = sw_optional_aggregate_leaf(p, type);
    if (leaf < 0) return value;
    int n = sw_type_nvals(p, type);
    int tags = n - 2;
    if (value.n != n)
        cf_die(line, "swift: optional aggregate field has the wrong shape");
    uint16_t count = sw_optional_safe_count_wires(p, type, value, line);
    SwVal payload;
    memset(&payload, 0, sizeof(payload));
    payload.type = leaf;
    payload.n = 2;
    payload.w[0] = value.w[n - 2];
    payload.w[1] = count;
    SwVal mat = sw_materialize_field_payload(p, payload, leaf, line);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = type;
    out.n = n;
    for (int i = 0; i < tags; i++) out.w[i] = value.w[i];
    out.w[n - 2] = mat.w[0];
    out.w[n - 1] = count;
    return out;
}

/* S9a/S9b/S11a: String, [Int] and optional String/[Int] method parameters get
 * private bounded copies at entry, like free-function parameters. */
static void sw_copy_value_param(SwiftParser *p, SwVar *v, int type, int line) {
    if (sw_is_array(p, type)) {
        uint32_t off = sw_array_alloc_site(p, SW_MAX_ARRAY, "array parameter",
                                           line);
        uint16_t src = sw_read_slot(v->slots[0]);
        uint16_t count = sw_read_slot(v->slots[1]);
        uint16_t dst = sw_glob_addr(off);
        sw_array_copy_dynamic(p, dst, src, count, line);
        sw_write_slot(v->slots[0], dst);
        return;
    }
    if (sw_is_string(p, type)) {
        uint32_t off = sw_string_alloc_site(p, SW_MAX_STRING, "string parameter",
                                            line);
        uint16_t src = sw_read_slot(v->slots[0]);
        uint16_t len = sw_read_slot(v->slots[1]);
        uint16_t dst = sw_glob_addr(off);
        sw_array_copy_dynamic(p, dst, src, len, line);
        sw_write_slot(v->slots[0], dst);
        return;
    }
    int leaf = sw_optional_aggregate_leaf(p, type);
    if (leaf >= 0) {
        int n = sw_type_nvals(p, type);
        int tags = n - 2;
        uint32_t off = sw_is_string(p, leaf)
            ? sw_string_alloc_site(p, SW_MAX_STRING, "string parameter", line)
            : sw_array_alloc_site(p, SW_MAX_ARRAY, "array parameter", line);
        uint16_t src = sw_read_slot(v->slots[tags]);
        uint16_t safe = sw_optional_safe_count_slots(p, type, v, line);
        uint16_t dst = sw_glob_addr(off);
        sw_array_copy_dynamic(p, dst, src, safe, line);
        sw_write_slot(v->slots[tags], dst);
        sw_write_slot(v->slots[tags + 1], safe);
    }
}

static void sw_store_optional_aggregate(SwiftParser *p, SwVar *v, SwVal value,
                                        int line) {
    value = sw_convert(p, value, v->type, line);
    int n = sw_type_nvals(p, v->type);
    int tags = n - 2;
    if (value.n != n)
        cf_die(line, "swift: optional aggregate has the wrong shape");
    uint16_t count = sw_optional_safe_count_wires(p, v->type, value, line);
    uint16_t dst = sw_read_slot(v->slots[tags]);
    sw_array_copy_dynamic(p, dst, value.w[n - 2], count, line);
    for (int i = 0; i < tags; i++)
        sw_write_slot(v->slots[i], value.w[i]);
    sw_write_slot(v->slots[n - 1], count);
}

static int sw_is_param(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_PARAM;
}

static SwGenericType *sw_gen_type_find(SwiftParser *p, const char *name);
static int sw_instantiate_generic_type(SwiftParser *p, SwGenericType *gt,
                                       const int *args, int nargs, int line);
static void sw_declare_generic_method(SwiftParser *p, SwFunc *m,
                                      const char *name, int owner_kind,
                                      int owner_index, int method_index,
                                      int is_mutating, int line);
static void sw_infer_conformer_associatives(SwiftParser *p, const char *kind,
                                            const char *name, SwFunc *methods,
                                            int nmethods, SwField *fields,
                                            int nfields, int *protos,
                                            int nproto, int *naliases,
                                            char alias_names[SW_MAX_TYPEALIASES][48],
                                            int *alias_types, int line);

static int sw_type_has_param(SwiftParser *p, int type) {
    if (type < 0) return 0;
    if (sw_is_param(p, type)) return 1;
    if (p->types[type].kind == SW_T_ASSOC ||
        p->types[type].kind == SW_T_ASSOC_PARAM) return 1;
    if (p->types[type].kind == SW_T_OPTIONAL)
        return sw_type_has_param(p, p->types[type].inner);
    return 0;
}

static int sw_find_alias_type(SwiftParser *p, int type_id, const char *name);
static int sw_find_param_assoc(SwiftParser *p, int ncon,
                               const int *constraints, const char *aname,
                               int *out_proto, int *out_assoc);

static SwVal sw_optional_none(SwiftParser *p, int want, int line) {
    SwType *wt = &p->types[want];
    int inner_n = sw_type_nvals(p, wt->inner);
    SwVal r;
    memset(&r, 0, sizeof(r));
    r.type = want;
    r.n = 1 + inner_n;
    r.w[0] = sw_const(0);
    for (int i = 0; i < inner_n; i++) r.w[1 + i] = sw_const(0);
    (void)line;
    return r;
}

static SwVal sw_dot_none_value(SwiftParser *p, int want, int line) {
    SwType *wt = &p->types[want];
    if (wt->kind != SW_T_ENUM)
        cf_die(line, "swift: '.none' requires an optional or enum type");
    SwEnum *en = &p->enums[wt->ref];
    for (int ci = 0; ci < en->ncases; ci++) {
        SwEnumCase *ec = &en->cases[ci];
        if (strcmp(ec->name, "none") != 0) continue;
        if (ec->nfields != 0)
            cf_die(line, "swift: enum case '.none' has an associated value");
        SwVal r;
        memset(&r, 0, sizeof(r));
        r.type = want;
        if (!en->has_payload) {
            r.n = 1;
            r.w[0] = sw_const(ec->value);
        } else {
            r.n = 1 + en->payload_nvals;
            r.w[0] = sw_const(ec->value);
            for (int i = 0; i < en->payload_nvals; i++) r.w[1 + i] = sw_const(0);
        }
        return r;
    }
    cf_die(line, "swift: '.none' requires an optional type or an enum with a payload-free 'none' case");
    return (SwVal){0};
}

static SwVal sw_convert(SwiftParser *p, SwVal v, int want, int line);

static SwVal sw_convert_some(SwiftParser *p, SwVal v, int want, int line) {
    SwType *wt = &p->types[want];
    if (wt->kind != SW_T_OPTIONAL)
        cf_die(line, "swift: '.some(...)' requires an optional type");
    int inner = wt->inner;
    int inner_n = sw_type_nvals(p, inner);
    SwVal payload;
    if (v.some_depth <= 1) {
        SwVal base;
        memset(&base, 0, sizeof(base));
        base.type = v.some_base;
        base.n = 1;
        base.w[0] = sw_const(0);
        payload = sw_convert(p, base, inner, line);
    } else {
        SwVal deeper = v;
        deeper.some_depth--;
        payload = sw_convert(p, deeper, inner, line);
    }
    if (payload.n != inner_n)
        cf_die(line, "swift: optional payload has the wrong shape");
    SwVal r;
    memset(&r, 0, sizeof(r));
    r.type = want;
    r.n = 1 + inner_n;
    r.w[0] = sw_const(1);
    for (int i = 0; i < inner_n; i++) r.w[1 + i] = payload.w[i];
    return r;
}

static SwVal sw_convert(SwiftParser *p, SwVal v, int want, int line) {
    if (v.type == SW_TYPE_VOID)
        cf_die(line, "swift: a Void array method result cannot be used as a value");
    if (want < 0) return v;
    if (v.is_borrow)
        cf_die(line, "swift: '&' is only supported for 'inout [Int]' parameters of "
               "free functions in the S6d subset");
    SwType *wt = &p->types[want];
    if (v.type == SW_TYPE_NIL) {
        if (wt->kind == SW_T_OPTIONAL)
            return sw_optional_none(p, want, line);
        cf_die(line, "swift: 'nil' requires an optional type");
    }
    if (v.type == SW_TYPE_DOT_NONE) {
        if (wt->kind == SW_T_OPTIONAL)
            return sw_optional_none(p, want, line);
        return sw_dot_none_value(p, want, line);
    }
    if (v.type == SW_TYPE_SOME)
        return sw_convert_some(p, v, want, line);
    if (v.type == SW_TYPE_INVALID)
        cf_die(line, "swift: invalid initializer");
    if (v.type == want) return v;
    if (wt->kind == SW_T_STRING) {
        if (!sw_is_string(p, v.type))
            cf_die(line, "swift: type mismatch: expected a String");
        return v;
    }
    if (wt->kind == SW_T_ARRAY) {
        if (!sw_is_array(p, v.type))
            cf_die(line, "swift: type mismatch: expected an array");
        SwType *vt = &p->types[v.type];
        if (vt->ref != wt->ref)
            cf_die(line, "swift: array element type mismatch");
        if (wt->inner != 0 && vt->inner != 0 && vt->inner != wt->inner)
            cf_die(line, "swift: array capacity mismatch in the S6a subset");
        /* A bare [Int] annotation adopts the initializer's concrete capacity. */
        return v;
    }
    if (wt->kind == SW_T_PROTOCOL) {
        SwiftParser *pp = p;
        int proto_ref = wt->ref;
        SwType *st = &pp->types[v.type];
        bool ok = false;
        const char *kind = "value";
        char tname[48] = "";
        int *protos = NULL;
        int nproto = 0;
        if (st->kind == SW_T_CLASS) {
            SwClass *cd = &pp->classes[st->ref];
            kind = "class";
            snprintf(tname, sizeof(tname), "%s", cd->name);
            protos = cd->protos;
            nproto = cd->nproto;
        } else if (st->kind == SW_T_STRUCT) {
            SwStruct *sd = &pp->structs[st->ref];
            kind = "struct";
            snprintf(tname, sizeof(tname), "%s", sd->name);
            protos = sd->protos;
            nproto = sd->nproto;
        } else if (st->kind == SW_T_ENUM) {
            SwEnum *en = &pp->enums[st->ref];
            kind = "enum";
            snprintf(tname, sizeof(tname), "%s", en->name);
            protos = en->protos;
            nproto = en->nproto;
        } else {
            cf_die(line, "swift: protocol '%s' requires a conforming class, struct or enum value",
                   pp->protocols[proto_ref].name);
        }
        for (int i = 0; i < nproto; i++)
            if (protos[i] == proto_ref) { ok = true; break; }
        if (!ok)
            cf_die(line, "swift: %s '%s' does not conform to protocol '%s'",
                   kind, tname, pp->protocols[proto_ref].name);
        SwVal r;
        memset(&r, 0, sizeof(r));
        r.type = want;
        r.n = 2;
        r.w[0] = sw_const(sw_type_tag(pp, v.type));
        if (st->kind == SW_T_CLASS) {
            if (v.n != 1) cf_die(line, "swift: malformed class value");
            r.w[1] = v.w[0];
        } else {
            int n = sw_type_nvals(pp, v.type);
            if (v.n != n) cf_die(line, "swift: malformed %s value", kind);
            uint16_t box = sw_alloc_words(pp, n, tname, line);
            uint8_t aux = sw_mem_aux_i64();
            for (int j = 0; j < n; j++)
                sw_node(OP_MEM_ST, 0, aux, box, WIRE_NONE, v.w[j], j * 8);
            r.w[1] = box;
        }
        return r;
    }
    if (wt->kind == SW_T_OPTIONAL) {
        int inner_n = sw_type_nvals(p, wt->inner);
        if (sw_is_optional(p, v.type)) {
            if (p->types[v.type].inner == wt->inner) { v.type = want; return v; }
            if (v.type == wt->inner) {
                if (v.n != inner_n)
                    cf_die(line, "swift: optional payload has the wrong shape");
                SwVal r;
                memset(&r, 0, sizeof(r));
                r.type = want;
                r.n = 1 + inner_n;
                r.w[0] = sw_const(1);
                for (int i = 0; i < inner_n; i++) r.w[1 + i] = v.w[i];
                return r;
            }
            int vin = p->types[v.type].inner;
            int vin_n = sw_type_nvals(p, vin);
            if (v.n == 1 + vin_n) {
                SwVal iv;
                memset(&iv, 0, sizeof(iv));
                iv.type = vin;
                iv.n = vin_n;
                for (int i = 0; i < vin_n; i++) iv.w[i] = v.w[1 + i];
                SwVal cv = sw_convert(p, iv, wt->inner, line);
                if (cv.n != inner_n)
                    cf_die(line, "swift: optional payload has the wrong shape");
                SwVal r;
                memset(&r, 0, sizeof(r));
                r.type = want;
                r.n = 1 + inner_n;
                r.w[0] = v.w[0];
                for (int i = 0; i < inner_n; i++)
                    r.w[1 + i] = sw_node(OP_MUX, FLAG_PURE, 0, cv.w[i],
                                         sw_const(0), v.w[0], 0);
                return r;
            }
        } else {
            SwVal inner = sw_convert(p, v, wt->inner, line);
            if (inner.n != inner_n)
                cf_die(line, "swift: optional payload has the wrong shape");
            SwVal r;
            memset(&r, 0, sizeof(r));
            r.type = want;
            r.n = 1 + inner_n;
            r.w[0] = sw_const(1);
            for (int i = 0; i < inner_n; i++) r.w[1 + i] = inner.w[i];
            return r;
        }
    }
    if ((wt->kind == SW_T_STRUCT && sw_is_struct(p, v.type) &&
         wt->ref == p->types[v.type].ref) ||
        (wt->kind == SW_T_CLASS && sw_is_class(p, v.type) &&
         wt->ref == p->types[v.type].ref)) {
        v.type = want;
        return v;
    }
    cf_die(line, "swift: type mismatch");
    return v;
}

/* --- lexer --------------------------------------------------------------- */

static int sw_is_id_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
static int sw_is_id(char c) {
    return sw_is_id_start(c) || (c >= '0' && c <= '9');
}

/* Scan a string chunk from inside the literal: l->pos is just past the
 * opening quote or just past the ')' of an interpolation. Stops after the
 * closing quote (interp = 0) or after '\(' (interp = 1), leaving l->pos at the
 * interpolated expression or past the closing quote. */
static void sw_lex_string_chunk(SwLexer *l, SwToken *t) {
    int n = 0;
    for (;;) {
        char ch = l->src[l->pos];
        if (!ch || ch == '\n')
            cf_die(l->line, "swift: unterminated string literal");
        if (ch == '"') { l->pos++; break; }
        if (ch == '\\') {
            char e = l->src[l->pos + 1];
            if (!e) cf_die(l->line, "swift: unterminated string literal");
            if (e == '(') { l->pos += 2; t->interp = 1; break; }
            if (e == 'u')
                cf_die(l->line, "swift: '\\u{...}' escapes are not in the S7a subset");
            switch (e) {
            case 'n': ch = '\n'; break;
            case 't': ch = '\t'; break;
            case 'r': ch = '\r'; break;
            case '0': ch = '\0'; break;
            case '\\': ch = '\\'; break;
            case '"': ch = '"'; break;
            case '\'': ch = '\''; break;
            default:
                cf_die(l->line, "swift: unknown escape '\\%c' in string literal", e);
            }
            l->pos += 2;
        } else {
            if ((unsigned char)ch > 0x7f)
                cf_die(l->line, "swift: non-ASCII string literals are not in the S7a subset");
            l->pos++;
        }
        if (n == SW_MAX_STRING)
            cf_die(l->line, "swift: string literal exceeds the %d-character limit",
                   SW_MAX_STRING);
        t->text[n++] = ch;
    }
    t->text[n] = 0;
    t->value = n;
    t->line = l->line;
    t->kind = SW_STR;
}

/* Skip one complete string literal whose opening quote is at src[*pos],
 * handling escapes, '\(' interpolations with balanced parentheses and nested
 * string literals. Updates *pos and *line, sets *interp when an interpolation
 * is present, and returns the decoded character count (filling out up to cap
 * characters while no interpolation has been seen). */
static int sw_skip_string(const char *src, int *pos, int *line, int *interp,
                          char *out, int cap) {
    int p = *pos;
    int n = 0;
    int decoded = 1;
    if (src[p] != '"') cf_die(*line, "swift: expected a string literal");
    p++;
    for (;;) {
        char ch = src[p];
        if (!ch || ch == '\n')
            cf_die(*line, "swift: unterminated string literal");
        if (ch == '"') { p++; break; }
        if (ch == '\\') {
            char e = src[p + 1];
            if (!e) cf_die(*line, "swift: unterminated string literal");
            if (e == '(') {
                *interp = 1;
                decoded = 0;
                p += 2;
                int depth = 1;
                while (depth > 0) {
                    char c2 = src[p];
                    if (!c2) cf_die(*line, "swift: unterminated string literal");
                    if (c2 == '\n') { (*line)++; p++; continue; }
                    if (c2 == '"') {
                        int nested_interp = 0;
                        (void)sw_skip_string(src, &p, line, &nested_interp, NULL, 0);
                        continue;
                    }
                    if (c2 == '(') depth++;
                    else if (c2 == ')') depth--;
                    p++;
                }
                continue;
            }
            if (e == 'u')
                cf_die(*line, "swift: '\\u{...}' escapes are not in the S7a subset");
            if (decoded) {
                char dch;
                switch (e) {
                case 'n': dch = '\n'; break;
                case 't': dch = '\t'; break;
                case 'r': dch = '\r'; break;
                case '0': dch = '\0'; break;
                case '\\': dch = '\\'; break;
                case '"': dch = '"'; break;
                case '\'': dch = '\''; break;
                default:
                    cf_die(*line, "swift: unknown escape '\\%c' in string literal", e);
                }
                if (out) {
                    if (n == cap)
                        cf_die(*line, "swift: string literal exceeds the %d-character limit", cap);
                    out[n++] = dch;
                }
            }
            p += 2;
            continue;
        }
        if ((unsigned char)ch > 0x7f)
            cf_die(*line, "swift: non-ASCII string literals are not in the S7a subset");
        if (decoded && out) {
            if (n == cap)
                cf_die(*line, "swift: string literal exceeds the %d-character limit", cap);
            out[n++] = ch;
        }
        p++;
    }
    *pos = p;
    return n;
}

static void sw_next(SwLexer *l) {
    SwToken *t = &l->t;
    memset(t, 0, sizeof(*t));
    for (;;) {
        while (l->src[l->pos] == ' ' || l->src[l->pos] == '\t' ||
               l->src[l->pos] == '\r' || l->src[l->pos] == '\n') {
            if (l->src[l->pos] == '\n') l->line++;
            l->pos++;
        }
        if (l->src[l->pos] == '/' && l->src[l->pos + 1] == '/') {
            while (l->src[l->pos] && l->src[l->pos] != '\n') l->pos++;
            continue;
        }
        break;
    }
    t->line = l->line;
    char c = l->src[l->pos];
    if (!c) { t->kind = SW_EOF; return; }
    if (sw_is_id_start(c)) {
        int n = 0;
        while (sw_is_id(l->src[l->pos])) {
            if (n < 63) t->text[n++] = l->src[l->pos];
            l->pos++;
        }
        t->text[n] = 0;
        t->kind = SW_ID;
        return;
    }
    if (c >= '0' && c <= '9') {
        long long value = 0;
        int n = 0;
        while (l->src[l->pos] >= '0' && l->src[l->pos] <= '9') {
            value = value * 10 + (l->src[l->pos] - '0');
            if (n < 63) t->text[n++] = l->src[l->pos];
            l->pos++;
        }
        t->text[n] = 0;
        t->value = value;
        t->kind = SW_INT;
        return;
    }
    if (c == '"') {
        int content_pos = l->pos + 1;
        int interp = 0;
        int n = sw_skip_string(l->src, &l->pos, &l->line, &interp, t->text,
                               SW_MAX_STRING);
        t->text[n] = 0;
        t->value = n;
        t->interp = interp;
        t->raw_pos = content_pos;
        t->kind = SW_STR;
        return;
    }
    static const char *three[] = {"===", "!==", "..<", "...", NULL};
    for (int i = 0; three[i]; i++) {
        if (l->src[l->pos] == three[i][0] && l->src[l->pos + 1] == three[i][1] &&
            l->src[l->pos + 2] == three[i][2]) {
            t->text[0] = three[i][0]; t->text[1] = three[i][1]; t->text[2] = three[i][2]; t->text[3] = 0;
            l->pos += 3;
            t->kind = SW_SYM;
            return;
        }
    }
    static const char *two[] = {"->", "==", "!=", "<=", ">=", "&&", "||", "??",
                                "+=", "-=", "*=", "/=", NULL};
    for (int i = 0; two[i]; i++) {
        if (l->src[l->pos] == two[i][0] && l->src[l->pos + 1] == two[i][1]) {
            t->text[0] = two[i][0]; t->text[1] = two[i][1]; t->text[2] = 0;
            l->pos += 2;
            t->kind = SW_SYM;
            return;
        }
    }
    t->text[0] = c; t->text[1] = 0;
    l->pos++;
    t->kind = SW_SYM;
}

/* --- parser helpers ------------------------------------------------------ */

static void sw_expect_sym(SwiftParser *p, const char *text) {
    if (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, text) != 0)
        cf_die(p->lex.t.line, "swift: expected '%s', found '%s'", text,
               p->lex.t.text[0] ? p->lex.t.text : "end of file");
    sw_next(&p->lex);
}

static int sw_accept_sym(SwiftParser *p, const char *text) {
    if (p->lex.t.kind == SW_SYM && strcmp(p->lex.t.text, text) == 0) {
        sw_next(&p->lex);
        return 1;
    }
    return 0;
}

static void sw_reject_generic_suffix(SwiftParser *p, const char *what, int line) {
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<"))
        cf_die(line,
               "swift: generic %s are only supported on structs, enums and classes in the S8c subset",
               what);
}

static int sw_tuple_type(SwiftParser *p, const int *types, int n, int line) {
    if (n < 1 || n > SW_MAX_FIELDS)
        cf_die(line, "swift: tuple arity out of range");
    for (int i = 0; i < n; i++) {
        if (sw_is_array(p, types[i]))
            cf_die(line, "swift: arrays in tuples are not in the S6a subset");
        if (sw_is_string(p, types[i]))
            cf_die(line, "swift: strings in tuples are not in the S7a subset");
    }
    for (int i = 0; i < p->struct_count; i++) {
        SwStruct *sd = &p->structs[i];
        if (!sd->is_tuple || sd->nfields != n) continue;
        int same = 1;
        for (int j = 0; j < n; j++)
            if (sd->fields[j].type != types[j]) { same = 0; break; }
        if (same) return sd->type_id;
    }
    if (p->struct_count == SW_MAX_STRUCTS)
        cf_die(line, "swift: too many structs/tuples");
    int idx = p->struct_count++;
    SwStruct *sd = &p->structs[idx];
    memset(sd, 0, sizeof(*sd));
    sd->is_tuple = 1;
    snprintf(sd->name, sizeof(sd->name), "__tuple_%d", idx);
    sd->type_id = sw_type_intern(p, SW_T_STRUCT, idx, 0);
    int off = 0;
    for (int i = 0; i < n; i++) {
        snprintf(sd->fields[i].name, sizeof(sd->fields[0].name), "%d", i);
        sd->fields[i].type = types[i];
        sd->field_off[i] = off;
        off += sw_type_nvals(p, types[i]);
        if (off > SW_MAX_WIRES)
            cf_die(line, "swift: tuple exceeds the flattened wire limit");
    }
    sd->nfields = n;
    sd->total_nvals = off;
    return sd->type_id;
}

static int sw_parse_type(SwiftParser *p) {
    int line = p->lex.t.line;
    int t;
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "[")) {
        sw_next(&p->lex);
        int elem = sw_parse_type(p);
        sw_expect_sym(p, "]");
        if ((p->generic_decl >= 0 || p->generic_type_decl >= 0) &&
            sw_is_param(p, elem))
            cf_die(line, "swift: array of a generic type parameter is not in the S8a subset");
        if (elem != SW_TYPE_INT)
            cf_die(line, "swift: array element type must be Int in the S6a subset");
        t = sw_type_intern(p, SW_T_ARRAY, elem, 0);
    } else if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
        sw_next(&p->lex);
        int parts[SW_MAX_FIELDS];
        int n = 0;
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))
            cf_die(line, "swift: empty tuples are not in the subset");
        for (;;) {
            if (n == SW_MAX_FIELDS) cf_die(line, "swift: tuple has too many elements");
            parts[n++] = sw_parse_type(p);
            if (!sw_accept_sym(p, ",")) break;
        }
        sw_expect_sym(p, ")");
        if (p->generic_decl >= 0 || p->generic_type_decl >= 0) {
            for (int i = 0; i < n; i++)
                if (sw_is_param(p, parts[i]))
                    cf_die(line, "swift: tuple with a generic type parameter is not in the S8a subset");
        }
        t = sw_tuple_type(p, parts, n, line);
    } else {
        if (p->lex.t.kind != SW_ID)
            cf_die(line, "swift: expected a type name");
        char name[64];
        snprintf(name, sizeof(name), "%s", p->lex.t.text);
        sw_next(&p->lex);
        int resolved = 0;
        int decl_param_idx = -1;
        int decl_outer = 0;
        int active_resolved = 0;
        if (p->type_gen_active >= 0) {
            SwGenericType *ga = &p->gen_types[p->type_gen_active];
            for (int i = 0; i < ga->ntypes; i++)
                if (!strcmp(name, ga->tnames[i])) {
                    t = p->type_gen_active_types[i];
                    resolved = 1;
                    active_resolved = 1;
                    break;
                }
        }
        if (!resolved && p->gen_active_generic >= 0) {
            SwGeneric *ga = &p->generics[p->gen_active_generic];
            for (int i = 0; i < ga->ntypes; i++)
                if (!strcmp(name, ga->tnames[i])) {
                    t = p->gen_active_types[i];
                    resolved = 1;
                    active_resolved = 1;
                    break;
                }
        }
        if (!resolved && p->generic_type_decl >= 0) {
            SwGenericType *gd = &p->gen_types[p->generic_type_decl];
            for (int i = 0; i < gd->ntypes; i++)
                if (!strcmp(name, gd->tnames[i])) {
                    t = sw_type_intern(p, SW_T_PARAM, i, 0);
                    resolved = 1;
                    decl_param_idx = i;
                    decl_outer = 1;
                    break;
                }
        }
        if (!resolved && p->generic_decl >= 0) {
            SwGeneric *gd = &p->generics[p->generic_decl];
            for (int i = 0; i < gd->ntypes; i++)
                if (!strcmp(name, gd->tnames[i])) {
                    t = sw_type_intern(p, SW_T_PARAM, i, 0);
                    resolved = 1;
                    decl_param_idx = i;
                    break;
                }
        }
        if (!resolved && p->protocol_decl >= 0) {
            SwProtocol *pr = &p->protocols[p->protocol_decl];
            for (int i = 0; i < pr->nassocs; i++)
                if (!strcmp(name, pr->assoc_names[i])) {
                    t = sw_type_intern(p, SW_T_ASSOC, p->protocol_decl, i);
                    resolved = 1;
                    break;
                }
        }
        if (resolved && p->lex.t.kind == SW_SYM &&
            !strcmp(p->lex.t.text, ".")) {
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                cf_die(p->lex.t.line, "swift: expected an associated type name after '.'");
            char aname[48];
            snprintf(aname, sizeof(aname), "%s", p->lex.t.text);
            int aline = p->lex.t.line;
            sw_next(&p->lex);
            if (decl_param_idx >= 0) {
                int ncon = 0;
                const int *con = NULL;
                if (decl_outer && p->generic_type_decl >= 0) {
                    SwGenericType *gd = &p->gen_types[p->generic_type_decl];
                    ncon = gd->nconstraints[decl_param_idx];
                    con = gd->constraints[decl_param_idx];
                } else if (!decl_outer && p->generic_decl >= 0) {
                    SwGeneric *gd = &p->generics[p->generic_decl];
                    ncon = gd->nconstraints[decl_param_idx];
                    con = gd->constraints[decl_param_idx];
                }
                int proto = -1, assoc = -1;
                if (!sw_find_param_assoc(p, ncon, con, aname, &proto, &assoc))
                    cf_die(aline,
                           "swift: associated type '%s' is not declared by constraints of generic parameter '%s'",
                           aname, name);
                t = sw_type_intern(p, SW_T_ASSOC_PARAM, decl_param_idx,
                                   proto * 32 + assoc);
            } else if (active_resolved) {
                int at = sw_find_alias_type(p, t, aname);
                if (at < 0)
                    cf_die(aline, "swift: type has no associated type '%s'", aname);
                t = at;
            } else {
                cf_die(aline, "swift: unexpected associated type access");
            }
        }
        if (!resolved) {
            SwGenericType *gt = sw_gen_type_find(p, name);
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
                if (!gt)
                    cf_die(line, "swift: '%s' is not a generic type", name);
                sw_next(&p->lex);
                int args[SW_MAX_GEN_PARAMS];
                int nargs = 0;
                for (;;) {
                    if (nargs == SW_MAX_GEN_PARAMS)
                        cf_die(line, "swift: too many type arguments");
                    int at = sw_parse_type(p);
                    if (sw_type_has_param(p, at))
                        cf_die(line,
                               "swift: generic type argument containing a type parameter is not in the S8c subset");
                    args[nargs++] = at;
                    if (!sw_accept_sym(p, ",")) break;
                }
                sw_expect_sym(p, ">");
                if (nargs != gt->ntypes)
                    cf_die(line,
                           "swift: generic type '%s' expects %d type arguments, got %d",
                           gt->name, gt->ntypes, nargs);
                t = sw_instantiate_generic_type(p, gt, args, nargs, line);
            } else if (gt) {
                cf_die(line,
                       "swift: generic type '%s' requires type arguments in the S8c subset",
                       name);
            } else {
                t = sw_type_lookup(p, name, line);
                if (p->types[t].kind == SW_T_PROTOCOL &&
                    p->protocols[p->types[t].ref].nassocs > 0)
                    cf_die(line,
                           "swift: protocol '%s' has associated types and cannot be used as an existential type in the S8d subset",
                           p->protocols[p->types[t].ref].name);
            }
        }
    }
    while (p->lex.t.kind == SW_SYM &&
           (!strcmp(p->lex.t.text, "?") || !strcmp(p->lex.t.text, "!") ||
            !strcmp(p->lex.t.text, "??"))) {
        if (p->generic_decl >= 0 && sw_is_param(p, t))
            cf_die(line, "swift: optional generic type parameter is not in the S8a subset");
        int twice = !strcmp(p->lex.t.text, "??");
        sw_next(&p->lex);
        t = sw_type_intern(p, SW_T_OPTIONAL, 0, t);
        if (twice) t = sw_type_intern(p, SW_T_OPTIONAL, 0, t);
    }
    return t;
}

static int sw_find_alias_type(SwiftParser *p, int type_id, const char *name) {
    if (type_id < 0) return -1;
    SwType *ty = &p->types[type_id];
    if (ty->kind == SW_T_STRUCT) {
        SwStruct *sd = &p->structs[ty->ref];
        for (int i = 0; i < sd->naliases; i++)
            if (!strcmp(sd->alias_names[i], name)) return sd->alias_types[i];
    } else if (ty->kind == SW_T_ENUM) {
        SwEnum *en = &p->enums[ty->ref];
        for (int i = 0; i < en->naliases; i++)
            if (!strcmp(en->alias_names[i], name)) return en->alias_types[i];
    } else if (ty->kind == SW_T_CLASS) {
        SwClass *cd = &p->classes[ty->ref];
        for (int i = 0; i < cd->naliases; i++)
            if (!strcmp(cd->alias_names[i], name)) return cd->alias_types[i];
    }
    return -1;
}

static int sw_find_param_assoc(SwiftParser *p, int ncon,
                               const int *constraints, const char *aname,
                               int *out_proto, int *out_assoc) {
    for (int c = 0; c < ncon; c++) {
        SwProtocol *pr = &p->protocols[constraints[c]];
        for (int ai = 0; ai < pr->nassocs; ai++)
            if (!strcmp(pr->assoc_names[ai], aname)) {
                *out_proto = constraints[c];
                *out_assoc = ai;
                return 1;
            }
    }
    return 0;
}

static int sw_type_conforms(SwiftParser *p, int type_id, int proto_idx) {
    if (type_id < 0) return 0;
    SwType *ty = &p->types[type_id];
    int *protos = NULL;
    int nproto = 0;
    if (ty->kind == SW_T_STRUCT) {
        protos = p->structs[ty->ref].protos;
        nproto = p->structs[ty->ref].nproto;
    } else if (ty->kind == SW_T_ENUM) {
        protos = p->enums[ty->ref].protos;
        nproto = p->enums[ty->ref].nproto;
    } else if (ty->kind == SW_T_CLASS) {
        protos = p->classes[ty->ref].protos;
        nproto = p->classes[ty->ref].nproto;
    } else {
        return 0;
    }
    for (int i = 0; i < nproto; i++)
        if (protos[i] == proto_idx) return 1;
    return 0;
}

/* S8c: substitute type parameters in a generic type template pattern. */
static int sw_subst_type(SwiftParser *p, int t, const int *args, int nargs) {
    if (t < 0) return t;
    if (sw_is_param(p, t)) {
        int k = p->types[t].ref;
        if (k < 0 || k >= nargs)
            cf_die(0, "swift: internal: generic type parameter out of range");
        return args[k];
    }
    if (p->types[t].kind == SW_T_ASSOC_PARAM) {
        int k = p->types[t].ref;
        int packed = p->types[t].inner;
        int proto = packed / 32;
        int ai = packed % 32;
        if (k < 0 || k >= nargs || proto < 0 || proto >= p->protocol_count)
            cf_die(0, "swift: internal: associated type projection out of range");
        const char *aname = p->protocols[proto].assoc_names[ai];
        int at = sw_find_alias_type(p, args[k], aname);
        if (at < 0)
            cf_die(0, "swift: type does not provide associated type '%s'", aname);
        return at;
    }
    if (p->types[t].kind == SW_T_OPTIONAL) {
        int inner = sw_subst_type(p, p->types[t].inner, args, nargs);
        return sw_type_intern(p, SW_T_OPTIONAL, 0, inner);
    }
    return t;
}

static void sw_check_generic_constraints(SwiftParser *p, const char *gname,
                                         char tnames[SW_MAX_GEN_PARAMS][48],
                                         int ntypes,
                                         int nconstraints[SW_MAX_GEN_PARAMS],
                                         int constraints[SW_MAX_GEN_PARAMS][SW_MAX_CONSTRAINTS],
                                         const int *args, int line) {
    for (int k = 0; k < ntypes; k++) {
        for (int c = 0; c < nconstraints[k]; c++) {
            int pi = constraints[k][c];
            if (!sw_type_conforms(p, args[k], pi))
                cf_die(line,
                       "swift: type does not conform to protocol '%s' required by generic parameter '%s' of '%s'",
                       p->protocols[pi].name, tnames[k], gname);
        }
    }
}

static void sw_type_display(SwiftParser *p, int t, char *out, size_t cap) {
    if (t < 0) { snprintf(out, cap, "Unknown"); return; }
    SwType *ty = &p->types[t];
    if (ty->kind == SW_T_INT) snprintf(out, cap, "Int");
    else if (ty->kind == SW_T_BOOL) snprintf(out, cap, "Bool");
    else if (ty->kind == SW_T_STRING) snprintf(out, cap, "String");
    else if (ty->kind == SW_T_ARRAY) snprintf(out, cap, "[Int]");
    else if (ty->kind == SW_T_OPTIONAL) {
        char inner[48];
        sw_type_display(p, ty->inner, inner, sizeof(inner));
        snprintf(out, cap, "%s?", inner);
    } else if (ty->kind == SW_T_STRUCT) {
        SwStruct *sd = &p->structs[ty->ref];
        snprintf(out, cap, "%s", sd->display_name[0] ? sd->display_name : sd->name);
    } else if (ty->kind == SW_T_ENUM) {
        snprintf(out, cap, "%s", p->enums[ty->ref].name);
    } else if (ty->kind == SW_T_CLASS) {
        snprintf(out, cap, "%s", p->classes[ty->ref].name);
    } else if (ty->kind == SW_T_PROTOCOL) {
        snprintf(out, cap, "%s", p->protocols[ty->ref].name);
    } else if (ty->kind == SW_T_ACTOR) {
        snprintf(out, cap, "%s", p->actors[ty->ref].name);
    } else {
        snprintf(out, cap, "T");
    }
}

static void sw_check_generic_equalities(SwiftParser *p, const char *gname,
                                        int neq, const int *eq_lhs,
                                        const int *eq_rhs, const int *args,
                                        int nargs, int line) {
    for (int i = 0; i < neq; i++) {
        int lt = sw_subst_type(p, eq_lhs[i], args, nargs);
        int rt = sw_subst_type(p, eq_rhs[i], args, nargs);
        if (lt != rt) {
            char ls[48], rs[48];
            sw_type_display(p, lt, ls, sizeof(ls));
            sw_type_display(p, rt, rs, sizeof(rs));
            cf_die(line,
                   "swift: where equality constraint is not satisfied for '%s' (%s == %s)",
                   gname, ls, rs);
        }
    }
}

static void sw_gen_method_to_func(SwiftParser *p, const SwGenMethod *gm,
                                  const int *args, int nargs, SwFunc *f,
                                  int line) {
    memset(f, 0, sizeof(*f));
    snprintf(f->name, sizeof(f->name), "%s", gm->name);
    f->nparams = gm->nparams;
    int flat = 0;
    for (int i = 0; i < gm->nparams; i++) {
        snprintf(f->pnames[i], sizeof(f->pnames[0]), "%s", gm->pnames[i]);
        f->ptypes[i] = sw_subst_type(p, gm->ptypes[i], args, nargs);
        flat += sw_type_nvals(p, f->ptypes[i]);
    }
    f->ret_type = sw_subst_type(p, gm->ret_type, args, nargs);
    if (flat > MAX_CALL_ARGS)
        cf_die(line, "swift: too many flattened parameters in generic type method");
    f->flat_arity = flat;
    f->is_mutating = gm->is_mutating;
    if (g_cf.core_count >= MAX_CORES)
        cf_die(line, "swift: too many functions for generic type");
    f->core = g_cf.core_count++;
    f->body_pos = gm->body_pos;
    f->body_line = gm->body_line;
    f->body_tok = gm->body_tok;
    f->is_emitted = 0;
}

static void sw_instantiate_generic_type_method(SwiftParser *p, int tpl,
                                               const SwGenMethod *gm,
                                               const int *args, int nargs,
                                               int owner_kind, int owner_index,
                                               int method_index, SwFunc *m,
                                               int line) {
    (void)line;
    SwSave saved = {p->lex.pos, p->lex.line, p->lex.t};
    int saved_tpl = p->type_gen_active;
    int saved_gen = p->generic_decl;
    int saved_types[SW_MAX_GEN_PARAMS];
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        saved_types[k] = p->type_gen_active_types[k];
    p->type_gen_active = tpl;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->type_gen_active_types[k] = k < nargs ? args[k] : 0;
    p->lex.pos = gm->sig_pos;
    p->lex.line = gm->sig_line;
    p->lex.t = gm->sig_tok;
    sw_declare_generic_method(p, m, gm->name, owner_kind, owner_index,
                              method_index, gm->is_mutating, gm->line);
    m->is_emitted = 1;
    p->lex.pos = saved.pos;
    p->lex.line = saved.line;
    p->lex.t = saved.t;
    p->type_gen_active = saved_tpl;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->type_gen_active_types[k] = saved_types[k];
    p->generic_decl = saved_gen;
}

/* S13a: replay a generic class initializer header against the concrete
 * enclosing type arguments, leaving only its own <U> parameters generic. */
static void sw_instantiate_generic_type_init(SwiftParser *p, int tpl,
                                             const SwGenMethod *gm,
                                             const int *args, int nargs,
                                             int owner_index, SwFunc *m,
                                             int line) {
    (void)line;
    SwSave saved = {p->lex.pos, p->lex.line, p->lex.t};
    int saved_tpl = p->type_gen_active;
    int saved_gen = p->generic_decl;
    int saved_types[SW_MAX_GEN_PARAMS];
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        saved_types[k] = p->type_gen_active_types[k];
    p->type_gen_active = tpl;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->type_gen_active_types[k] = k < nargs ? args[k] : 0;
    p->lex.pos = gm->sig_pos;
    p->lex.line = gm->sig_line;
    p->lex.t = gm->sig_tok;
    sw_declare_generic_method(p, m, "init", 3, owner_index, -1, 0, gm->line);
    m->is_generic = 1;
    p->lex.pos = saved.pos;
    p->lex.line = saved.line;
    p->lex.t = saved.t;
    p->type_gen_active = saved_tpl;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->type_gen_active_types[k] = saved_types[k];
    p->generic_decl = saved_gen;
}

/* S8c: monomorphize a generic struct/enum/class declaration for one type
 * argument vector, reusing existing concrete type/method paths. */
static int sw_instantiate_generic_type(SwiftParser *p, SwGenericType *gt,
                                       const int *args, int nargs, int line) {
    if (nargs != gt->ntypes)
        cf_die(line, "swift: generic type '%s' expects %d type arguments, got %d",
               gt->name, gt->ntypes, nargs);
    sw_check_generic_constraints(p, gt->name, gt->tnames, gt->ntypes,
                                 gt->nconstraints, gt->constraints, args, line);
    sw_check_generic_equalities(p, gt->name, gt->neq, gt->eq_lhs, gt->eq_rhs,
                                args, nargs, line);
    int tpl = (int)(gt - p->gen_types);
    for (int i = 0; i < p->gen_type_inst_count; i++) {
        if (p->gen_type_inst_tpl[i] != tpl) continue;
        int same = 1;
        for (int k = 0; k < nargs; k++)
            if (p->gen_type_inst_args[i][k] != args[k]) { same = 0; break; }
        if (same) return p->gen_type_inst_type[i];
    }
    if (p->gen_type_inst_count == SW_MAX_GEN_TYPE_INST)
        cf_die(line,
               "swift: too many generic type instances (limit %d) in the S8c subset",
               SW_MAX_GEN_TYPE_INST);
    for (int i = 0; i < p->gen_type_build_count; i++) {
        if (p->gen_type_build_tpl[i] != tpl) continue;
        int same = 1;
        for (int k = 0; k < nargs; k++)
            if (p->gen_type_build_args[i][k] != args[k]) { same = 0; break; }
        if (same)
            cf_die(line, "swift: recursive generic types are not in the S8c subset");
    }
    if (p->gen_type_build_count == SW_MAX_GEN_TYPE_INST)
        cf_die(line, "swift: generic type instantiation nesting too deep");
    int bidx = p->gen_type_build_count++;
    p->gen_type_build_tpl[bidx] = tpl;
    p->gen_type_build_nargs[bidx] = nargs;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->gen_type_build_args[bidx][k] = k < nargs ? args[k] : 0;

    int iid = p->gen_type_inst_count;
    char tname[48];
    snprintf(tname, sizeof(tname), "%s__g%d", gt->name, iid);
    int type_id = 0;

    if (gt->kind == 1) {
        if (p->struct_count == SW_MAX_STRUCTS)
            cf_die(line, "swift: too many structs");
        int idx = p->struct_count++;
        SwStruct *sd = &p->structs[idx];
        memset(sd, 0, sizeof(*sd));
        snprintf(sd->name, sizeof(sd->name), "%s", tname);
        {
            char disp[64];
            int pos = snprintf(disp, sizeof(disp), "%s<", gt->name);
            for (int k = 0; k < nargs && pos < (int)sizeof(disp) - 1; k++) {
                char an[48];
                sw_type_display(p, args[k], an, sizeof(an));
                pos += snprintf(disp + pos, sizeof(disp) - (size_t)pos,
                                "%s%s", k ? ", " : "", an);
            }
            if (pos < (int)sizeof(disp) - 1)
                snprintf(disp + pos, sizeof(disp) - (size_t)pos, ">");
            snprintf(sd->display_name, sizeof(sd->display_name), "%s", disp);
        }
        sd->type_id = sw_type_intern(p, SW_T_STRUCT, idx, 0);
        sd->nproto = gt->nproto;
        for (int i = 0; i < gt->nproto; i++) sd->protos[i] = gt->protos[i];
        sd->from_generic = 1;
        sd->gen_tpl = tpl;
        for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
            sd->gen_types[k] = k < nargs ? args[k] : 0;
        int off = 0;
        for (int i = 0; i < gt->nfields; i++) {
            int ft = sw_subst_type(p, gt->fields[i].ftype, args, nargs);
            int fn = sw_type_nvals(p, ft);
            if (fn > SW_MAX_WIRES || off + fn > SW_MAX_WIRES)
                cf_die(line, "swift: generic type '%s' exceeds the flattened wire limit",
                       gt->name);
            int fi = sd->nfields++;
            snprintf(sd->fields[fi].name, sizeof(sd->fields[fi].name), "%s",
                     gt->fields[i].name);
            sd->fields[fi].type = ft;
            sd->fields[fi].is_let = gt->fields[i].is_let;
            sd->field_off[fi] = off;
            off += fn;
        }
        sd->total_nvals = off;
        if (gt->nmethods > SW_MAX_METHODS)
            cf_die(line, "swift: too many methods in generic type '%s'", gt->name);
        for (int i = 0; i < gt->nmethods; i++) {
            if (gt->methods[i].is_generic) {
                SwFunc *m = &sd->methods[sd->nmethods];
                sw_instantiate_generic_type_method(p, tpl, &gt->methods[i],
                                                   args, nargs, 1, idx,
                                                   sd->nmethods, m, line);
                sd->nmethods++;
            } else {
                sw_gen_method_to_func(p, &gt->methods[i], args, nargs,
                                      &sd->methods[sd->nmethods++], line);
            }
        }
        sd->naliases = gt->naliases;
        for (int i = 0; i < gt->naliases && i < SW_MAX_TYPEALIASES; i++) {
            snprintf(sd->alias_names[i], sizeof(sd->alias_names[i]), "%s",
                     gt->alias_names[i]);
            sd->alias_types[i] = sw_subst_type(p, gt->alias_types[i], args, nargs);
        }
        sw_infer_conformer_associatives(p, "struct", sd->name, sd->methods,
                                        sd->nmethods, sd->fields, sd->nfields,
                                        sd->protos, sd->nproto, &sd->naliases,
                                        sd->alias_names, sd->alias_types, line);
        type_id = sd->type_id;
    } else if (gt->kind == 2) {
        if (p->enum_count == SW_MAX_ENUMS)
            cf_die(line, "swift: too many enums");
        int idx = p->enum_count++;
        SwEnum *en = &p->enums[idx];
        memset(en, 0, sizeof(*en));
        snprintf(en->name, sizeof(en->name), "%s", tname);
        en->type_id = sw_type_intern(p, SW_T_ENUM, idx, 0);
        en->nproto = gt->nproto;
        for (int i = 0; i < gt->nproto; i++) en->protos[i] = gt->protos[i];
        en->from_generic = 1;
        en->gen_tpl = tpl;
        for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
            en->gen_types[k] = k < nargs ? args[k] : 0;
        for (int ci = 0; ci < gt->ncases; ci++) {
            SwGenCase *gc = &gt->cases[ci];
            if (en->ncases == SW_MAX_ENUM_CASES)
                cf_die(line, "swift: too many enum cases");
            SwEnumCase *ec = &en->cases[en->ncases++];
            memset(ec, 0, sizeof(*ec));
            snprintf(ec->name, sizeof(ec->name), "%s", gc->name);
            ec->value = gc->value;
            ec->nfields = gc->nfields;
            int off = 0;
            for (int fi = 0; fi < gc->nfields; fi++) {
                int ft = sw_subst_type(p, gc->field_types[fi], args, nargs);
                snprintf(ec->field_names[fi], sizeof(ec->field_names[fi]), "%s",
                         gc->field_names[fi]);
                ec->field_types[fi] = ft;
                ec->field_off[fi] = off;
                off += sw_type_nvals(p, ft);
                if (off > SW_MAX_WIRES - 1)
                    cf_die(line, "swift: enum payload exceeds the wire limit");
            }
            ec->total_nvals = off;
            if (gc->nfields > 0) {
                en->has_payload = 1;
                if (off > en->payload_nvals) en->payload_nvals = off;
            }
        }
        if (gt->nmethods > SW_MAX_METHODS)
            cf_die(line, "swift: too many methods in generic type '%s'", gt->name);
        for (int i = 0; i < gt->nmethods; i++) {
            if (gt->methods[i].is_generic) {
                SwFunc *m = &en->methods[en->nmethods];
                sw_instantiate_generic_type_method(p, tpl, &gt->methods[i],
                                                   args, nargs, 2, idx,
                                                   en->nmethods, m, line);
                en->nmethods++;
            } else {
                sw_gen_method_to_func(p, &gt->methods[i], args, nargs,
                                      &en->methods[en->nmethods++], line);
            }
        }
        en->naliases = gt->naliases;
        for (int i = 0; i < gt->naliases && i < SW_MAX_TYPEALIASES; i++) {
            snprintf(en->alias_names[i], sizeof(en->alias_names[i]), "%s",
                     gt->alias_names[i]);
            en->alias_types[i] = sw_subst_type(p, gt->alias_types[i], args, nargs);
        }
        sw_infer_conformer_associatives(p, "enum", en->name, en->methods,
                                        en->nmethods, NULL, 0, en->protos,
                                        en->nproto, &en->naliases,
                                        en->alias_names, en->alias_types, line);
        type_id = en->type_id;
    } else if (gt->kind == 3) {
        if (p->class_count == SW_MAX_CLASSES)
            cf_die(line, "swift: too many classes");
        int idx = p->class_count++;
        SwClass *cd = &p->classes[idx];
        memset(cd, 0, sizeof(*cd));
        snprintf(cd->name, sizeof(cd->name), "%s", tname);
        cd->type_id = sw_type_intern(p, SW_T_CLASS, idx, 0);
        cd->nproto = gt->nproto;
        for (int i = 0; i < gt->nproto; i++) cd->protos[i] = gt->protos[i];
        cd->from_generic = 1;
        cd->gen_tpl = tpl;
        for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
            cd->gen_types[k] = k < nargs ? args[k] : 0;
        int off = 0;
        for (int i = 0; i < gt->nfields; i++) {
            int ft = sw_subst_type(p, gt->fields[i].ftype, args, nargs);
            int fn = sw_type_nvals(p, ft);
            if (fn > SW_MAX_WIRES || off + fn > SW_MAX_WIRES)
                cf_die(line, "swift: class '%s' exceeds the flattened field limit",
                       gt->name);
            int fi = cd->nfields++;
            snprintf(cd->fields[fi].name, sizeof(cd->fields[fi].name), "%s",
                     gt->fields[i].name);
            cd->fields[fi].type = ft;
            cd->fields[fi].is_let = gt->fields[i].is_let;
            cd->field_off[fi] = off;
            off += fn;
        }
        cd->total_nvals = off;
        if (gt->has_init) {
            if (gt->init.is_generic) {
                sw_instantiate_generic_type_init(p, tpl, &gt->init, args, nargs,
                                                 idx, &cd->init, line);
                cd->has_init = 1;
            } else {
                sw_gen_method_to_func(p, &gt->init, args, nargs, &cd->init, line);
                cd->init.ret_type = 0;
                cd->has_init = 1;
            }
        }
        if (gt->nmethods > SW_MAX_METHODS)
            cf_die(line, "swift: too many methods in generic type '%s'", gt->name);
        for (int i = 0; i < gt->nmethods; i++) {
            if (gt->methods[i].is_generic) {
                SwFunc *m = &cd->methods[cd->nmethods];
                sw_instantiate_generic_type_method(p, tpl, &gt->methods[i],
                                                   args, nargs, 3, idx,
                                                   cd->nmethods, m, line);
                cd->nmethods++;
            } else {
                sw_gen_method_to_func(p, &gt->methods[i], args, nargs,
                                      &cd->methods[cd->nmethods++], line);
            }
        }
        if (cd->nfields > 0 && !cd->has_init)
            cf_die(line, "swift: class '%s' requires an explicit init", gt->name);
        cd->naliases = gt->naliases;
        for (int i = 0; i < gt->naliases && i < SW_MAX_TYPEALIASES; i++) {
            snprintf(cd->alias_names[i], sizeof(cd->alias_names[i]), "%s",
                     gt->alias_names[i]);
            cd->alias_types[i] = sw_subst_type(p, gt->alias_types[i], args, nargs);
        }
        sw_infer_conformer_associatives(p, "class", cd->name, cd->methods,
                                        cd->nmethods, cd->fields, cd->nfields,
                                        cd->protos, cd->nproto, &cd->naliases,
                                        cd->alias_names, cd->alias_types, line);
        type_id = cd->type_id;
    } else {
        cf_die(line, "swift: internal: unknown generic type kind");
    }

    p->gen_type_inst_tpl[iid] = tpl;
    p->gen_type_inst_nargs[iid] = nargs;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->gen_type_inst_args[iid][k] = k < nargs ? args[k] : 0;
    p->gen_type_inst_type[iid] = type_id;
    p->gen_type_inst_count++;
    p->gen_type_build_count--;
    return type_id;
}

static SwVal sw_read_var(SwiftParser *p, SwVar *v) {
    (void)p;
    SwVal r;
    memset(&r, 0, sizeof(r));
    r.type = v->type;
    r.n = v->n;
    for (int i = 0; i < v->n; i++) r.w[i] = sw_read_slot(v->slots[i]);
    r.lv_var = v;
    r.lv_off = 0;
    return r;
}

static void sw_write_var(SwiftParser *p, SwVar *v, SwVal value) {
    value = sw_convert(p, value, v->type, p->lex.t.line);
    for (int i = 0; i < v->n; i++)
        sw_write_slot(v->slots[i], i < value.n ? value.w[i] : sw_const(0));
}

static int sw_lv_valid(SwVal v) {
    return v.lv_mem || v.lv_var != NULL;
}

/* S10a/S10b/S12: a local variable's own String/array storage can be mutated
 * in place; a field (or an optional payload inside a local) gets a private
 * copy so sibling copies keep their old arena block. */
static int sw_lv_direct_local(SwiftParser *p, SwVal v) {
    (void)p;
    return !v.lv_mem && v.lv_var && v.lv_off == 0 &&
           v.lv_var->type == v.type;
}

static void sw_lv_store_wires(SwiftParser *p, SwVal lv, SwVal value, int line) {
    (void)p;
    if (!sw_lv_valid(lv))
        cf_die(line, "swift: assignment target is not an lvalue");
    if (value.n != lv.n)
        cf_die(line, "swift: assigned value has the wrong shape");
    if (lv.lv_mem) {
        uint8_t aux = sw_mem_aux_i64();
        for (int j = 0; j < lv.n; j++)
            sw_node(OP_MEM_ST, 0, aux, lv.lv_base, WIRE_NONE, value.w[j],
                    lv.lv_byte_off + j * 8);
        return;
    }
    if (lv.lv_off < 0 || lv.lv_off + lv.n > SW_MAX_WIRES)
        cf_die(line, "swift: lvalue slot offset is out of bounds");
    for (int j = 0; j < lv.n; j++)
        sw_write_slot(lv.lv_var->slots[lv.lv_off + j], value.w[j]);
}

/* Store through an lvalue, giving String/array/optional-aggregate fields
 * fresh immutable field-arena storage for value semantics. */
static void sw_lv_store_value(SwiftParser *p, SwVal lv, SwVal value, int line) {
    if (!sw_lv_valid(lv))
        cf_die(line, "swift: assignment target is not an lvalue");
    value = sw_convert(p, value, lv.type, line);
    if (value.n != lv.n)
        cf_die(line, "swift: assigned value has the wrong shape");
    if (sw_lv_direct_local(p, lv) && sw_is_string(p, lv.type)) {
        sw_string_store(p, lv.lv_var, value, line);
        return;
    }
    if (sw_lv_direct_local(p, lv) && sw_is_array(p, lv.type)) {
        sw_array_store(p, lv.lv_var, value, line);
        return;
    }
    if (sw_is_string(p, lv.type) || sw_is_array(p, lv.type) ||
        sw_optional_aggregate_leaf(p, lv.type) >= 0)
        value = sw_copy_aggregate_field(p, value, lv.type, line);
    sw_lv_store_wires(p, lv, value, line);
}

static SwVar *sw_find_var(SwiftParser *p, const char *name) {
    for (unsigned i = p->var_count; i > 0; i--)
        if (strcmp(p->vars[i - 1].name, name) == 0) return &p->vars[i - 1];
    return NULL;
}

static SwVar *sw_var(SwiftParser *p, const char *name, int line) {
    SwVar *v = sw_find_var(p, name);
    if (!v) cf_die(line, "swift: unknown variable '%s'", name);
    return v;
}

static SwFunc *sw_func(SwiftParser *p, const char *name) {
    for (unsigned i = 0; i < p->func_count; i++)
        if (strcmp(p->funcs[i].name, name) == 0) return &p->funcs[i];
    return NULL;
}

static SwGeneric *sw_generic(SwiftParser *p, const char *name) {
    for (int i = 0; i < p->generic_count; i++)
        if (p->generics[i].owner_kind == 0 &&
            strcmp(p->generics[i].name, name) == 0)
            return &p->generics[i];
    return NULL;
}

static SwStruct *sw_struct_find(SwiftParser *p, const char *name) {
    for (int i = 0; i < p->struct_count; i++)
        if (!strcmp(p->structs[i].name, name)) return &p->structs[i];
    return NULL;
}

static SwEnum *sw_enum_find(SwiftParser *p, const char *name) {
    for (int i = 0; i < p->enum_count; i++)
        if (!strcmp(p->enums[i].name, name)) return &p->enums[i];
    return NULL;
}

static SwClass *sw_class_find(SwiftParser *p, const char *name) {
    for (int i = 0; i < p->class_count; i++)
        if (!strcmp(p->classes[i].name, name)) return &p->classes[i];
    return NULL;
}

static SwGenericType *sw_gen_type_find(SwiftParser *p, const char *name) {
    for (int i = 0; i < p->gen_type_count; i++)
        if (!strcmp(p->gen_types[i].name, name)) return &p->gen_types[i];
    return NULL;
}

static int sw_class_field_index(SwClass *cd, const char *name) {
    for (int i = 0; i < cd->nfields; i++)
        if (!strcmp(cd->fields[i].name, name)) return i;
    return -1;
}

static int sw_class_method_index(SwClass *cd, const char *name) {
    for (int i = 0; i < cd->nmethods; i++)
        if (!strcmp(cd->methods[i].name, name)) return i;
    return -1;
}

static SwActor *sw_actor_find(SwiftParser *p, const char *name) {
    for (int i = 0; i < p->actor_count; i++)
        if (!strcmp(p->actors[i].name, name)) return &p->actors[i];
    return NULL;
}

static int sw_actor_field_index(SwActor *ac, const char *name) {
    for (int i = 0; i < ac->nfields; i++)
        if (!strcmp(ac->fields[i].name, name)) return i;
    return -1;
}

static int sw_actor_method_index(SwActor *ac, const char *name) {
    for (int i = 0; i < ac->nmethods; i++)
        if (!strcmp(ac->methods[i].name, name)) return i;
    return -1;
}

static int sw_actor_total_instances(SwiftParser *p) {
    int total = 0;
    for (int i = 0; i < p->actor_count; i++) total += p->actors[i].ninstances;
    return total;
}

static SwActorInstance *sw_actor_first_instance(SwiftParser *p) {
    for (int i = 0; i < p->actor_count; i++)
        if (p->actors[i].ninstances > 0) return &p->actors[i].inst[0];
    return NULL;
}

static SwProtocol *sw_protocol_find(SwiftParser *p, const char *name) {
    for (int i = 0; i < p->protocol_count; i++)
        if (!strcmp(p->protocols[i].name, name)) return &p->protocols[i];
    return NULL;
}

static int sw_protocol_method_index(SwProtocol *pr, const char *name) {
    for (int i = 0; i < pr->nmethods; i++)
        if (!strcmp(pr->methods[i].name, name)) return i;
    return -1;
}

static int sw_protocol_prop_index(SwProtocol *pr, const char *name) {
    for (int i = 0; i < pr->nprops; i++)
        if (!strcmp(pr->props[i].name, name)) return i;
    return -1;
}

static int sw_struct_method_index(SwStruct *sd, const char *name) {
    for (int i = 0; i < sd->nmethods; i++)
        if (!strcmp(sd->methods[i].name, name)) return i;
    return -1;
}

static int sw_enum_method_index(SwEnum *en, const char *name) {
    for (int i = 0; i < en->nmethods; i++)
        if (!strcmp(en->methods[i].name, name)) return i;
    return -1;
}

static int sw_type_tag(SwiftParser *p, int type) {
    if (type < 0) return 0;
    SwType *t = &p->types[type];
    if (t->kind == SW_T_CLASS) return SW_TAG_CLASS_BASE + t->ref;
    if (t->kind == SW_T_STRUCT) return SW_TAG_STRUCT_BASE + t->ref;
    if (t->kind == SW_T_ENUM) return SW_TAG_ENUM_BASE + t->ref;
    return 0;
}

/* --- IR helpers ---------------------------------------------------------- */

static int sw_printf(void) {
    for (unsigned i = 0; i < g_cf.extern_count; i++)
        if (strcmp(g_cf.externs[i].name, "printf") == 0) return (int)i;
    if (g_cf.extern_count == MAX_EXTERNS)
        cf_die(0, "swift: too many native symbols");
    unsigned id = g_cf.extern_count++;
    CType format = {.base = TY_I8, .ptr_depth = 1};
    ExternFn *e = &g_cf.externs[id];
    *e = (ExternFn){.ret_type = (CType){.base = TY_I32}, .num_params = 1,
                    .is_variadic = 1,
                    .param_offset = cf_reserve_param_types(1)};
    cf_str_terminate(e->name, CF_STR_LIT("printf"));
    g_cf.param_types[e->param_offset] = format;
    (void)format;
    return (int)id;
}

static void sw_emit_printf(SwiftParser *p, const char *text, int has_value,
                           uint16_t value) {
    int id = sw_printf();
    char fmt[512];
    int n = snprintf(fmt, sizeof(fmt), "%s%s", text, has_value ? "%lld" : "");
    if (n < 0 || (size_t)n >= sizeof(fmt))
        cf_die(0, "swift: print format string too long");
    uint32_t format = cf_store_literal(fmt, (size_t)n + 1);
    uint16_t address = sw_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE,
                               WIRE_NONE, WIRE_NONE, (int32_t)format);
    uint16_t a0 = sw_node(OP_ARG, 0, 0, address, WIRE_NONE, WIRE_NONE, 8);
    g_cf.nodes[a0].next = UINT16_MAX;
    uint16_t call;
    if (has_value) {
        uint16_t a1 = sw_node(OP_ARG, 0, 1, value, WIRE_NONE, WIRE_NONE, 8);
        g_cf.nodes[a1].next = 0;
        call = sw_node(OP_EXTERN_CALL, 0, 2, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
        g_cf.nodes[call].next = 1;
    } else {
        call = sw_node(OP_EXTERN_CALL, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
        g_cf.nodes[call].next = 0;
    }
    p->core->has_calls = true;
}

static void sw_print_text(SwiftParser *p, const char *text) {
    sw_emit_printf(p, text, 0, WIRE_NONE);
}

/* S7b: string output goes through libc putchar natively, and the Verilog
 * backend turns the same call into a simulation-only $write("%c"). */
static void sw_emit_putchar(SwiftParser *p, uint16_t value) {
    CType i32 = {.base = TY_I32};
    CType params[1];
    params[0] = i32;
    (void)sw_extern_call(p, "putchar", i32, &value, 1, params, 0);
}

static void sw_print_value(SwiftParser *p, int type, SwVal value, int line) {
    if (type == SW_TYPE_VOID)
        cf_die(line, "swift: cannot print a Void array method result");
    if (type < 0)
        cf_die(line, "swift: cannot print an untyped optional value");
    int want = sw_type_nvals(p, type);
    if (value.n != want)
        cf_die(line, "swift: print value has the wrong shape");
    SwType *t = &p->types[type];
    if (t->kind == SW_T_INT) {
        sw_emit_printf(p, "", 1, value.w[0]);
        return;
    }
    if (t->kind == SW_T_CLASS)
        cf_die(line, "swift: print of a class is not in the subset");
    if (t->kind == SW_T_ACTOR)
        cf_die(line, "swift: print of an actor is not in the S5b subset");
    if (t->kind == SW_T_RANGE)
        cf_die(line, "swift: print of a range is not in the S6c subset");
    if (t->kind == SW_T_ARRAY) {
        sw_print_text(p, "[");
        unsigned i_slot = sw_new_slot(p->core);
        sw_write_slot(i_slot, sw_const(0));
        uint32_t loop = cf_new_label(line);
        uint32_t body = cf_new_label(line);
        uint32_t sep = cf_new_label(line);
        uint32_t after_sep = cf_new_label(line);
        uint32_t done = cf_new_label(line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
        uint16_t i = sw_read_slot(i_slot);
        uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i,
                                value.w[1], WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)body);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)body);
        uint16_t nonzero = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, i,
                                   sw_const(0), WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, nonzero, WIRE_NONE, WIRE_NONE, (int32_t)sep);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)after_sep);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)sep);
        sw_print_text(p, ", ");
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)after_sep);
        uint16_t addr = sw_array_elem_addr(p, value.w[0], i, line);
        uint16_t word = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr,
                                WIRE_NONE, WIRE_NONE, 0);
        sw_emit_printf(p, "", 1, word);
        sw_write_slot(i_slot, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1),
                                      WIRE_NONE, 0));
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        sw_print_text(p, "]");
        return;
    }
    if (t->kind == SW_T_STRING) {
        unsigned i_slot = sw_new_slot(p->core);
        sw_write_slot(i_slot, sw_const(0));
        uint32_t loop = cf_new_label(line);
        uint32_t body = cf_new_label(line);
        uint32_t done = cf_new_label(line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
        uint16_t i = sw_read_slot(i_slot);
        uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i,
                                value.w[1], WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)body);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)body);
        uint16_t addr = sw_array_elem_addr(p, value.w[0], i, line);
        uint16_t ch = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr,
                              WIRE_NONE, WIRE_NONE, 0);
        sw_emit_putchar(p, ch);
        sw_write_slot(i_slot, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1),
                                      WIRE_NONE, 0));
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        return;
    }
    if (t->kind == SW_T_PROTOCOL)
        cf_die(line, "swift: print of a protocol value is not in the subset");
    if (t->kind == SW_T_BOOL) {
        uint32_t true_lbl = cf_new_label(line);
        uint32_t done = cf_new_label(line);
        sw_node(OP_BRNZ, 0, 0, value.w[0], WIRE_NONE, WIRE_NONE, (int32_t)true_lbl);
        sw_print_text(p, "false");
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)true_lbl);
        sw_print_text(p, "true");
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        return;
    }
    if (t->kind == SW_T_STRUCT) {
        SwStruct *sd = &p->structs[t->ref];
        char head[96];
        if (sd->is_tuple) {
            sw_print_text(p, "(");
        } else {
            snprintf(head, sizeof(head), "%s(",
                     sd->display_name[0] ? sd->display_name : sd->name);
            sw_print_text(p, head);
        }
        for (int i = 0; i < sd->nfields; i++) {
            if (i > 0) sw_print_text(p, ", ");
            if (!sd->is_tuple) {
                char label[96];
                snprintf(label, sizeof(label), "%s: ", sd->fields[i].name);
                sw_print_text(p, label);
            }
            int ft = sd->fields[i].type;
            int fn = sw_type_nvals(p, ft);
            SwVal fv;
            memset(&fv, 0, sizeof(fv));
            fv.type = ft;
            fv.n = fn;
            for (int j = 0; j < fn; j++)
                fv.w[j] = value.w[sd->field_off[i] + j];
            if (sw_is_string(p, ft)) sw_print_text(p, "\"");
            sw_print_value(p, ft, fv, line);
            if (sw_is_string(p, ft)) sw_print_text(p, "\"");
        }
        sw_print_text(p, ")");
        return;
    }
    if (t->kind == SW_T_OPTIONAL) {
        int inner = t->inner;
        int inner_n = sw_type_nvals(p, inner);
        if (value.n != 1 + inner_n)
            cf_die(line, "swift: malformed optional in print");
        uint32_t some = cf_new_label(line);
        uint32_t done = cf_new_label(line);
        sw_node(OP_BRNZ, 0, 0, value.w[0], WIRE_NONE, WIRE_NONE, (int32_t)some);
        sw_print_text(p, "nil");
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)some);
        sw_print_text(p, "Optional(");
        SwVal payload;
        memset(&payload, 0, sizeof(payload));
        payload.type = inner;
        payload.n = inner_n;
        for (int i = 0; i < inner_n; i++) payload.w[i] = value.w[1 + i];
        if (sw_is_string(p, inner)) sw_print_text(p, "\"");
        sw_print_value(p, inner, payload, line);
        if (sw_is_string(p, inner)) sw_print_text(p, "\"");
        sw_print_text(p, ")");
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        return;
    }
    /* Payload-free and payload enums print the case name and its values. */
    SwEnum *en = &p->enums[t->ref];
    uint32_t done = cf_new_label(line);
    for (int ci = 0; ci < en->ncases; ci++) {
        SwEnumCase *ec = &en->cases[ci];
        int last = ci == en->ncases - 1;
        uint32_t body = 0, next = 0;
        if (!last) {
            body = cf_new_label(line);
            next = cf_new_label(line);
            uint16_t cv = sw_const(ec->value);
            uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                   value.w[0], cv, WIRE_NONE, 0);
            sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)body);
            sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)body);
        }
        sw_print_text(p, ec->name);
        if (ec->nfields > 0) {
            sw_print_text(p, "(");
            for (int fi = 0; fi < ec->nfields; fi++) {
                if (fi > 0) sw_print_text(p, ", ");
                if (ec->field_names[fi][0]) {
                    char label[64];
                    snprintf(label, sizeof(label), "%s: ", ec->field_names[fi]);
                    sw_print_text(p, label);
                }
                int ft = ec->field_types[fi];
                int fn = sw_type_nvals(p, ft);
                SwVal fv;
                memset(&fv, 0, sizeof(fv));
                fv.type = ft;
                fv.n = fn;
                for (int j = 0; j < fn; j++)
                    fv.w[j] = value.w[1 + ec->field_off[fi] + j];
                if (sw_is_string(p, ft)) sw_print_text(p, "\"");
                sw_print_value(p, ft, fv, line);
                if (sw_is_string(p, ft)) sw_print_text(p, "\"");
            }
            sw_print_text(p, ")");
        }
        if (!last) {
            sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
        }
    }
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
}

/* S9a/S9b: detach a returned String or array from the callee's per-site
 * storage so repeated calls in one expression keep their own values. */
static void sw_detach_return(SwiftParser *p, int ret_type, SwVal *r, int line) {
    if (sw_is_string(p, ret_type)) {
        if (r->n != 2) cf_die(line, "swift: malformed String return");
        uint32_t off = sw_string_alloc_site(p, SW_MAX_STRING, "string return",
                                            line);
        uint16_t dst = sw_glob_addr(off);
        sw_array_copy_dynamic(p, dst, r->w[0], r->w[1], line);
        r->w[0] = dst;
    } else if (sw_is_array(p, ret_type)) {
        if (r->n != 2) cf_die(line, "swift: malformed array return");
        uint32_t off = sw_array_alloc_site(p, SW_MAX_ARRAY, "array return",
                                           line);
        uint16_t dst = sw_glob_addr(off);
        sw_array_copy_dynamic(p, dst, r->w[0], r->w[1], line);
        r->w[0] = dst;
    } else {
        int leaf = sw_optional_aggregate_leaf(p, ret_type);
        if (leaf < 0) return;
        int n = sw_type_nvals(p, ret_type);
        if (r->n != n) cf_die(line, "swift: malformed optional aggregate return");
        uint32_t off = sw_is_string(p, leaf)
            ? sw_string_alloc_site(p, SW_MAX_STRING, "optional string return", line)
            : sw_array_alloc_site(p, SW_MAX_ARRAY, "optional array return", line);
        uint16_t count = sw_optional_safe_count_wires(p, ret_type, *r, line);
        uint16_t dst = sw_glob_addr(off);
        sw_array_copy_dynamic(p, dst, r->w[n - 2], count, line);
        r->w[n - 2] = dst;
        r->w[n - 1] = count;
    }
}

static SwVal sw_call(SwiftParser *p, SwFunc *f, SwVal *args, unsigned nargs,
                     int line) {
    if ((int)nargs != f->nparams)
        cf_die(line, "swift: '%s' expects %d arguments, got %u", f->name,
               f->nparams, nargs);
    uint16_t flat[MAX_CALL_ARGS];
    unsigned nf = 0;
    SwVar *borrowed[16];
    unsigned nborrow = 0;
    for (unsigned i = 0; i < nargs; i++) {
        if ((f->inout_mask >> i) & 1u) {
            if (!args[i].is_borrow)
                cf_die(line, "swift: parameter %u of '%s' is inout; pass '&variable'",
                       i, f->name);
            if (!args[i].lv_var || !sw_is_array(p, args[i].type) || args[i].n != 2)
                cf_die(line, "swift: inout parameter %u of '%s' requires an array variable",
                       i, f->name);
            for (unsigned k = 0; k < nborrow; k++)
                if (borrowed[k] == args[i].lv_var)
                    cf_die(line, "swift: overlapping inout access to '%s' is not in "
                           "the S6d subset", args[i].lv_var->name);
            borrowed[nborrow++] = args[i].lv_var;
            /* S6f: an inout callee can replace the array with one of a
             * different length, so the caller's literal capacity is no
             * longer a static bound for later constant indices/slices. */
            if (p->types[args[i].lv_var->type].inner != 0)
                args[i].lv_var->type =
                    sw_type_intern(p, SW_T_ARRAY, SW_TYPE_INT, 0);
            /* Borrow: pass the caller's pointer and live count unchanged. */
            for (int j = 0; j < 2; j++) {
                if (nf == MAX_CALL_ARGS)
                    cf_die(line, "swift: too many flattened arguments");
                flat[nf++] = args[i].w[j];
            }
            continue;
        }
        if (args[i].is_borrow)
            cf_die(line, "swift: argument %u of '%s' is not an inout parameter",
                   i, f->name);
        SwVal a = sw_convert(p, args[i], f->ptypes[i], line);
        if (a.n != sw_type_nvals(p, f->ptypes[i]))
            cf_die(line, "swift: argument %u of '%s' has the wrong shape", i, f->name);
        for (int j = 0; j < a.n; j++) {
            if (nf == MAX_CALL_ARGS) cf_die(line, "swift: too many flattened arguments");
            flat[nf++] = a.w[j];
        }
    }
    SwVal r = sw_call_flat(p, f->core, flat, nf, f->ret_type, borrowed,
                           nborrow, line);
    sw_detach_return(p, f->ret_type, &r, line);
    return r;
}

/* S8a/S13b: infer and validate generic arguments for a call without creating
 * an instance (protocol requirements use this to specialize their signature,
 * then each conformer/default instantiates its own body). */
static void sw_generic_infer_types(SwiftParser *p, SwGeneric *g, SwVal *args,
                                   unsigned nargs, int line, int *types) {
    if ((int)nargs != g->nparams)
        cf_die(line, "swift: '%s' expects %d arguments, got %u", g->name,
               g->nparams, nargs);
    int bound[SW_MAX_GEN_PARAMS];
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++) {
        types[k] = 0;
        bound[k] = 0;
    }
    for (int i = 0; i < g->nparams; i++) {
        int pat = g->ptypes[i];
        if (!sw_is_param(p, pat)) continue;
        int k = p->types[pat].ref;
        if (args[i].type < 0 || args[i].type == SW_TYPE_VOID)
            cf_die(line, "swift: cannot infer generic type parameter '%s' for '%s'",
                   g->tnames[k], g->name);
        int at = sw_generic_infer_actual(p, args[i].type);
        if (!bound[k]) {
            types[k] = at;
            bound[k] = 1;
        } else if (types[k] != at) {
            cf_die(line,
                   "swift: conflicting inferred types for generic parameter '%s' of '%s'",
                   g->tnames[k], g->name);
        }
    }
    for (int k = 0; k < g->ntypes; k++)
        if (!bound[k])
            cf_die(line, "swift: cannot infer generic type parameter '%s' for '%s'",
                   g->tnames[k], g->name);
    sw_check_generic_constraints(p, g->name, g->tnames, g->ntypes,
                                 g->nconstraints, g->constraints, types, line);
    sw_check_generic_equalities(p, g->name, g->neq, g->eq_lhs, g->eq_rhs,
                                types, g->ntypes, line);
}

/* S8a: infer type arguments from the concrete argument types and return the
 * memoized monomorphized instance, creating its core id on first use. */
static SwFunc *sw_generic_instantiate(SwiftParser *p, SwGeneric *g, SwVal *args,
                                      unsigned nargs, int line) {
    int types[SW_MAX_GEN_PARAMS];
    sw_generic_infer_types(p, g, args, nargs, line, types);
    int gi = (int)(g - p->generics);
    for (int i = 0; i < p->gen_inst_count; i++) {
        if (p->gen_inst_generic[i] != gi) continue;
        int same = 1;
        for (int k = 0; k < g->ntypes; k++)
            if (p->gen_inst_types[i][k] != types[k]) { same = 0; break; }
        if (same) return &p->gen_inst[i];
    }
    if (p->gen_inst_count == SW_MAX_GEN_INSTANCES)
        cf_die(line, "swift: too many generic function instances (limit %d) in the S8a subset",
               SW_MAX_GEN_INSTANCES);
    if (g_cf.core_count >= MAX_CORES)
        cf_die(line, "swift: too many functions for generic instantiation");
    int idx = p->gen_inst_count++;
    SwFunc *f = &p->gen_inst[idx];
    memset(f, 0, sizeof(*f));
    snprintf(f->name, sizeof(f->name), "%s", g->name);
    f->core = g_cf.core_count++;
    f->nparams = g->nparams;
    int flat = 0;
    for (int i = 0; i < g->nparams; i++) {
        snprintf(f->pnames[i], sizeof(f->pnames[0]), "%s", g->pnames[i]);
        int t = sw_subst_type(p, g->ptypes[i], types, g->ntypes);
        f->ptypes[i] = t;
        flat += sw_type_nvals(p, t);
    }
    f->ret_type = sw_subst_type(p, g->ret_type, types, g->ntypes);
    f->flat_arity = flat;
    f->inout_mask = g->inout_mask;
    f->is_mutating = g->is_mutating;
    if (flat > MAX_CALL_ARGS)
        cf_die(line, "swift: generic instance '%s' has too many flattened parameters",
               g->name);
    p->gen_inst_generic[idx] = gi;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->gen_inst_types[idx][k] = k < g->ntypes ? types[k] : 0;
    return f;
}

/* --- expressions --------------------------------------------------------- */

static int sw_precedence(const char *op) {
    if (!strcmp(op, "||")) return 1;
    if (!strcmp(op, "&&")) return 2;
    if (!strcmp(op, "==") || !strcmp(op, "!=") ||
        !strcmp(op, "===") || !strcmp(op, "!==")) return 3;
    if (!strcmp(op, "<") || !strcmp(op, "<=") || !strcmp(op, ">") || !strcmp(op, ">=")) return 4;
    if (!strcmp(op, "..<") || !strcmp(op, "...")) return 5;
    if (!strcmp(op, "??")) return 5;
    if (!strcmp(op, "+") || !strcmp(op, "-")) return 6;
    if (!strcmp(op, "*") || !strcmp(op, "/") || !strcmp(op, "%")) return 7;
    return 0;
}

static SwVal sw_expr(SwiftParser *p, int minprec);

static void sw_parse_call_args(SwiftParser *p, SwVal *args, unsigned *out_n,
                               int line) {
    unsigned n = 0;
    sw_expect_sym(p, "(");
    if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
        for (;;) {
            if (n == 64) cf_die(line, "swift: too many arguments");
            SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
            if (p->lex.t.kind == SW_ID) {
                sw_next(&p->lex);
                if (!sw_accept_sym(p, ":")) {
                    p->lex.pos = save.pos;
                    p->lex.line = save.line;
                    p->lex.t = save.t;
                }
            }
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "&")) {
                int aline = p->lex.t.line;
                sw_next(&p->lex);
                if (p->lex.t.kind != SW_ID)
                    cf_die(aline, "swift: '&' requires an array variable name in the "
                           "S6d subset");
                SwToken vname = p->lex.t;
                sw_next(&p->lex);
                SwVar *bv = sw_find_var(p, vname.text);
                if (!bv)
                    cf_die(aline, "swift: unknown variable '%s'", vname.text);
                if (bv->is_pending)
                    cf_die(aline, "swift: cannot pass async let value '%s' inout", vname.text);
                if (!sw_is_array(p, bv->type))
                    cf_die(aline, "swift: '&' requires an array variable in the S6d subset");
                if (p->lex.t.kind == SW_SYM &&
                    (!strcmp(p->lex.t.text, "[") || !strcmp(p->lex.t.text, ".")))
                    cf_die(aline, "swift: only whole 'inout [Int]' variables are "
                           "supported in the S6d subset");
                args[n] = sw_read_var(p, bv);
                args[n].is_borrow = 1;
                n++;
            } else {
                args[n++] = sw_expr(p, 1);
            }
            if (!sw_accept_sym(p, ",")) break;
        }
    }
    sw_expect_sym(p, ")");
    *out_n = n;
}

static SwVal sw_class_construct(SwiftParser *p, SwClass *cd, int line) {
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    SwFunc *init = cd->has_init ? &cd->init : NULL;
    if (init && init->is_generic)
        init = sw_generic_instantiate(p, &p->generics[init->gen_index],
                                      args, nargs, line);
    if (init) {
        if ((int)nargs != init->nparams)
            cf_die(line, "swift: class '%s' init expects %d arguments, got %u",
                   cd->name, init->nparams, nargs);
    } else if (nargs != 0) {
        cf_die(line, "swift: class '%s' has no init taking arguments", cd->name);
    }
    uint16_t obj = sw_alloc_object(p, cd, line);
    if (init) {
        uint16_t flat[MAX_CALL_ARGS];
        unsigned nf = 0;
        flat[nf++] = obj;
        for (unsigned i = 0; i < nargs; i++) {
            SwVal a = sw_convert(p, args[i], init->ptypes[i], line);
            if (a.n != sw_type_nvals(p, init->ptypes[i]))
                cf_die(line, "swift: argument %u of class '%s' init has the wrong shape",
                       i, cd->name);
            for (int j = 0; j < a.n; j++) {
                if (nf == MAX_CALL_ARGS) cf_die(line, "swift: too many flattened arguments");
                flat[nf++] = a.w[j];
            }
        }
        (void)sw_call_flat(p, init->core, flat, nf, 0, NULL, 0, line);
    }
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = cd->type_id;
    out.n = 1;
    out.w[0] = obj;
    return out;
}

static SwVal sw_class_call_method(SwiftParser *p, SwClass *cd, SwFunc *m,
                                  uint16_t self_wire, int line) {
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    if (m->is_generic)
        m = sw_generic_instantiate(p, &p->generics[m->gen_index], args, nargs,
                                   line);
    if ((int)nargs != m->nparams)
        cf_die(line, "swift: method '%s.%s' expects %d arguments, got %u",
               cd->name, m->name, m->nparams, nargs);
    uint16_t flat[MAX_CALL_ARGS];
    unsigned nf = 0;
    flat[nf++] = self_wire;
    for (unsigned i = 0; i < nargs; i++) {
        SwVal a = sw_convert(p, args[i], m->ptypes[i], line);
        if (a.n != sw_type_nvals(p, m->ptypes[i]))
            cf_die(line, "swift: argument %u of method '%s.%s' has the wrong shape",
                   i, cd->name, m->name);
        for (int j = 0; j < a.n; j++) {
            if (nf == MAX_CALL_ARGS) cf_die(line, "swift: too many flattened arguments");
            flat[nf++] = a.w[j];
        }
    }
    SwVal r = sw_call_flat(p, m->core, flat, nf, m->ret_type, NULL, 0, line);
    sw_detach_return(p, m->ret_type, &r, line);
    return r;
}

static SwVal sw_value_call_method(SwiftParser *p, int type_id, const char *type_name,
                                   SwFunc *m, SwVal self, int line) {
    int self_n = sw_type_nvals(p, type_id);
    if (self.n != self_n)
        cf_die(line, "swift: malformed %s self value", type_name);
    if (m->is_mutating && p->in_value_method && !p->in_mutating_method)
        cf_die(line, "swift: mutating method '%s.%s' cannot be called from a non-mutating method",
               type_name, m->name);
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    if (m->is_generic)
        m = sw_generic_instantiate(p, &p->generics[m->gen_index], args, nargs,
                                   line);
    if ((int)nargs != m->nparams)
        cf_die(line, "swift: method '%s.%s' expects %d arguments, got %u",
               type_name, m->name, m->nparams, nargs);
    uint16_t flat[MAX_CALL_ARGS];
    unsigned nf = 0;
    for (int j = 0; j < self_n; j++) {
        if (nf == MAX_CALL_ARGS) cf_die(line, "swift: too many flattened arguments");
        flat[nf++] = self.w[j];
    }
    for (unsigned i = 0; i < nargs; i++) {
        SwVal a = sw_convert(p, args[i], m->ptypes[i], line);
        if (a.n != sw_type_nvals(p, m->ptypes[i]))
            cf_die(line, "swift: argument %u of method '%s.%s' has the wrong shape",
                   i, type_name, m->name);
        for (int j = 0; j < a.n; j++) {
            if (nf == MAX_CALL_ARGS) cf_die(line, "swift: too many flattened arguments");
            flat[nf++] = a.w[j];
        }
    }
    if (!m->is_mutating) {
        SwVal r = sw_call_flat(p, m->core, flat, nf, m->ret_type, NULL, 0,
                               line);
        sw_detach_return(p, m->ret_type, &r, line);
        return r;
    }
    if (!self.lv_var)
        cf_die(line, "swift: mutating method '%s.%s' requires a variable or field receiver",
               type_name, m->name);
    if (self.lv_off < 0 || self.lv_off + self_n > SW_MAX_WIRES)
        cf_die(line, "swift: mutating method receiver is out of bounds");
    uint16_t buf = sw_call_raw(p, m->core, flat, nf, line);
    uint8_t aux = sw_mem_aux_i64();
    for (int j = 0; j < self_n; j++) {
        uint16_t updated = sw_node(OP_MEM_LD, FLAG_PURE, aux, buf, WIRE_NONE,
                                   WIRE_NONE, j * 8);
        sw_write_slot(self.lv_var->slots[self.lv_off + j], updated);
    }
    int ret_n = sw_type_nvals(p, m->ret_type);
    if (ret_n > SW_MAX_WIRES)
        cf_die(line, "swift: mutating method return exceeds the wire limit");
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = m->ret_type;
    out.n = ret_n;
    for (int j = 0; j < ret_n; j++)
        out.w[j] = sw_node(OP_MEM_LD, FLAG_PURE, aux, buf, WIRE_NONE,
                           WIRE_NONE, (self_n + j) * 8);
    sw_detach_return(p, m->ret_type, &out, line);
    return out;
}

static SwVal sw_class_load_field(SwiftParser *p, SwClass *cd, int fi,
                                 uint16_t ptr, int line) {
    int ft = cd->fields[fi].type;
    int fn = sw_type_nvals(p, ft);
    if (fn > SW_MAX_WIRES) cf_die(line, "swift: class field exceeds the wire limit");
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = ft;
    out.n = fn;
    uint8_t aux = sw_mem_aux_i64();
    for (int j = 0; j < fn; j++)
        out.w[j] = sw_node(OP_MEM_LD, FLAG_PURE, aux, ptr, WIRE_NONE,
                           WIRE_NONE, (cd->field_off[fi] + j) * 8);
    return out;
}

static void sw_proto_case(SwiftParser *p, uint16_t tag_wire, int tag,
                          SwFunc *impl, int ret_type, uint16_t ptr,
                          int boxed_words, const uint16_t *argflat, unsigned narg,
                          unsigned *result_slots, int nret, uint32_t end, int line) {
    uint32_t match = cf_new_label(line);
    uint32_t next = cf_new_label(line);
    uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                           tag_wire, sw_const(tag), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)match);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match);
    uint16_t flat[MAX_CALL_ARGS];
    unsigned nf = 0;
    if (boxed_words < 0) {
        /* Classes are reference values: the receiver is the object pointer. */
        flat[nf++] = ptr;
    } else {
        uint8_t aux = sw_mem_aux_i64();
        for (int j = 0; j < boxed_words; j++) {
            if (nf == MAX_CALL_ARGS) cf_die(line, "swift: too many flattened arguments");
            flat[nf++] = sw_node(OP_MEM_LD, FLAG_PURE, aux, ptr, WIRE_NONE,
                                 WIRE_NONE, j * 8);
        }
    }
    for (unsigned k = 0; k < narg; k++) {
        if (nf == MAX_CALL_ARGS) cf_die(line, "swift: too many flattened arguments");
        flat[nf++] = argflat[k];
    }
    SwVal res = sw_call_flat(p, impl->core, flat, nf, ret_type, NULL, 0, line);
    for (int j = 0; j < nret; j++) sw_write_slot(result_slots[j], res.w[j]);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
}

static void sw_proto_case_mut_value(SwiftParser *p, uint16_t tag_wire, int tag,
                                    SwFunc *impl, int ret_type, uint16_t ptr,
                                    int self_n, const uint16_t *argflat, unsigned narg,
                                    unsigned *result_slots, int nret,
                                    unsigned updated_ptr_slot, uint32_t end, int line) {
    (void)ret_type;
    uint32_t match = cf_new_label(line);
    uint32_t next = cf_new_label(line);
    uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                           tag_wire, sw_const(tag), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)match);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match);
    uint16_t flat[MAX_CALL_ARGS];
    unsigned nf = 0;
    uint8_t aux = sw_mem_aux_i64();
    for (int j = 0; j < self_n; j++) {
        if (nf == MAX_CALL_ARGS) cf_die(line, "swift: too many flattened arguments");
        flat[nf++] = sw_node(OP_MEM_LD, FLAG_PURE, aux, ptr, WIRE_NONE,
                             WIRE_NONE, j * 8);
    }
    for (unsigned k = 0; k < narg; k++) {
        if (nf == MAX_CALL_ARGS) cf_die(line, "swift: too many flattened arguments");
        flat[nf++] = argflat[k];
    }
    uint16_t buf = sw_call_raw(p, impl->core, flat, nf, line);
    uint16_t box = sw_alloc_words(p, self_n, "protocol value", line);
    for (int j = 0; j < self_n; j++) {
        uint16_t w = sw_node(OP_MEM_LD, FLAG_PURE, aux, buf, WIRE_NONE,
                             WIRE_NONE, j * 8);
        sw_node(OP_MEM_ST, 0, aux, box, WIRE_NONE, w, j * 8);
    }
    sw_write_slot(updated_ptr_slot, box);
    for (int j = 0; j < nret; j++) {
        uint16_t w = sw_node(OP_MEM_LD, FLAG_PURE, aux, buf, WIRE_NONE,
                             WIRE_NONE, (self_n + j) * 8);
        sw_write_slot(result_slots[j], w);
    }
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
}

static void sw_proto_case_default(SwiftParser *p, uint16_t tag_wire, int tag,
                                   SwFunc *impl, uint16_t ptr,
                                   const uint16_t *argflat, unsigned narg,
                                   unsigned *result_slots, int nret,
                                   uint32_t end, int line) {
    uint32_t match = cf_new_label(line);
    uint32_t next = cf_new_label(line);
    uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                           tag_wire, sw_const(tag), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)match);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match);
    uint16_t flat[MAX_CALL_ARGS];
    unsigned nf = 0;
    flat[nf++] = tag_wire;
    flat[nf++] = ptr;
    for (unsigned k = 0; k < narg; k++) {
        if (nf == MAX_CALL_ARGS) cf_die(line, "swift: too many flattened protocol arguments");
        flat[nf++] = argflat[k];
    }
    SwVal res = sw_call_flat(p, impl->core, flat, nf, impl->ret_type, NULL, 0, line);
    for (int j = 0; j < nret; j++) sw_write_slot(result_slots[j], res.w[j]);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
}

/* S13b: instantiate a generic default implementation for the call's argument
 * types, or return the concrete default core for a non-generic requirement. */
static SwFunc *sw_proto_default_impl(SwiftParser *p, SwFunc *orig, SwVal *args,
                                     unsigned nargs, int line) {
    if (!orig->is_generic) return orig;
    return sw_generic_instantiate(p, &p->generics[orig->default_gen_index],
                                  args, nargs, line);
}

static SwVal sw_proto_call(SwiftParser *p, SwProtocol *pr, SwFunc *req,
                           SwVal receiver, SwVal *args, unsigned nargs, int line) {
    SwFunc *orig_req = req;
    SwFunc spec;
    if (req->is_generic) {
        SwGeneric *rg = &p->generics[req->gen_index];
        int types[SW_MAX_GEN_PARAMS];
        sw_generic_infer_types(p, rg, args, nargs, line, types);
        spec = *req;
        spec.is_generic = 0;
        int flat = 0;
        for (int i = 0; i < rg->nparams; i++) {
            spec.ptypes[i] = sw_subst_type(p, rg->ptypes[i], types, rg->ntypes);
            flat += sw_type_nvals(p, spec.ptypes[i]);
        }
        spec.ret_type = sw_subst_type(p, rg->ret_type, types, rg->ntypes);
        if (flat + 2 > MAX_CALL_ARGS)
            cf_die(line, "swift: too many flattened protocol arguments");
        req = &spec;
    }
    if ((int)nargs != req->nparams)
        cf_die(line, "swift: protocol method '%s.%s' expects %d arguments, got %u",
               pr->name, req->name, req->nparams, nargs);
    if (receiver.n != 2 || !sw_is_protocol(p, receiver.type))
        cf_die(line, "swift: malformed protocol value");
    if (req->is_mutating && (!receiver.lv_var || receiver.lv_off < 0 ||
                             receiver.lv_off + 2 > SW_MAX_WIRES))
        cf_die(line, "swift: mutating protocol method '%s.%s' requires a variable or field receiver",
               pr->name, req->name);
    uint16_t argflat[MAX_CALL_ARGS];
    unsigned narg = 0;
    for (unsigned i = 0; i < nargs; i++) {
        SwVal a = sw_convert(p, args[i], req->ptypes[i], line);
        if (a.n != sw_type_nvals(p, req->ptypes[i]))
            cf_die(line, "swift: protocol method argument %u has the wrong shape", i);
        for (int j = 0; j < a.n; j++) {
            if (narg + 1 >= MAX_CALL_ARGS)
                cf_die(line, "swift: too many flattened protocol arguments");
            argflat[narg++] = a.w[j];
        }
    }
    int nret = sw_type_nvals(p, req->ret_type);
    if (nret > SW_MAX_WIRES) cf_die(line, "swift: protocol return exceeds the wire limit");
    unsigned result_slots[SW_MAX_WIRES];
    for (int i = 0; i < nret; i++) {
        result_slots[i] = sw_new_slot(p->core);
        sw_write_slot(result_slots[i], sw_const(0));
    }
    unsigned updated_ptr_slot = 0;
    if (req->is_mutating) {
        updated_ptr_slot = sw_new_slot(p->core);
        sw_write_slot(updated_ptr_slot, receiver.w[1]);
    }
    uint32_t end = cf_new_label(line);
    int pr_idx = (int)(pr - p->protocols);
    int found = 0;
    SwFunc *def_impl = NULL;
    for (int ci = 0; ci < p->class_count; ci++) {
        SwClass *c = &p->classes[ci];
        bool conforms = false;
        for (int k = 0; k < c->nproto; k++)
            if (c->protos[k] == pr_idx) { conforms = true; break; }
        if (!conforms) continue;
        int mi = sw_class_method_index(c, req->name);
        if (mi < 0) {
            if (!req->has_default)
                cf_die(line, "swift: class '%s' does not implement '%s.%s'",
                       c->name, pr->name, req->name);
            if (!def_impl)
                def_impl = sw_proto_default_impl(p, orig_req, args, nargs, line);
            sw_proto_case_default(p, receiver.w[0], SW_TAG_CLASS_BASE + ci,
                                  def_impl, receiver.w[1], argflat, narg,
                                  result_slots, nret, end, line);
            found++;
            continue;
        }
        SwFunc *impl = &c->methods[mi];
        if (impl->is_generic)
            impl = sw_generic_instantiate(p, &p->generics[impl->gen_index],
                                          args, nargs, line);
        sw_proto_case(p, receiver.w[0], SW_TAG_CLASS_BASE + ci,
                      impl, req->ret_type, receiver.w[1], -1,
                      argflat, narg, result_slots, nret, end, line);
        found++;
    }
    for (int si = 0; si < p->struct_count; si++) {
        SwStruct *sd = &p->structs[si];
        if (sd->is_tuple) continue;
        bool conforms = false;
        for (int k = 0; k < sd->nproto; k++)
            if (sd->protos[k] == pr_idx) { conforms = true; break; }
        if (!conforms) continue;
        int mi = sw_struct_method_index(sd, req->name);
        if (mi < 0) {
            if (!req->has_default)
                cf_die(line, "swift: struct '%s' does not implement '%s.%s'",
                       sd->name, pr->name, req->name);
            if (!def_impl)
                def_impl = sw_proto_default_impl(p, orig_req, args, nargs, line);
            sw_proto_case_default(p, receiver.w[0], SW_TAG_STRUCT_BASE + si,
                                  def_impl, receiver.w[1], argflat, narg,
                                  result_slots, nret, end, line);
            found++;
            continue;
        }
        SwFunc *impl = &sd->methods[mi];
        if (impl->is_generic)
            impl = sw_generic_instantiate(p, &p->generics[impl->gen_index],
                                          args, nargs, line);
        int self_n = sw_type_nvals(p, sd->type_id);
        if (req->is_mutating) {
            if (!impl->is_mutating)
                cf_die(line, "swift: struct '%s' method '%s' must be mutating",
                       sd->name, req->name);
            sw_proto_case_mut_value(p, receiver.w[0], SW_TAG_STRUCT_BASE + si,
                                    impl, req->ret_type, receiver.w[1], self_n,
                                    argflat, narg, result_slots, nret,
                                    updated_ptr_slot, end, line);
        } else {
            sw_proto_case(p, receiver.w[0], SW_TAG_STRUCT_BASE + si,
                          impl, req->ret_type, receiver.w[1], self_n,
                          argflat, narg, result_slots, nret, end, line);
        }
        found++;
    }
    for (int ei = 0; ei < p->enum_count; ei++) {
        SwEnum *en = &p->enums[ei];
        bool conforms = false;
        for (int k = 0; k < en->nproto; k++)
            if (en->protos[k] == pr_idx) { conforms = true; break; }
        if (!conforms) continue;
        int mi = sw_enum_method_index(en, req->name);
        if (mi < 0) {
            if (!req->has_default)
                cf_die(line, "swift: enum '%s' does not implement '%s.%s'",
                       en->name, pr->name, req->name);
            if (!def_impl)
                def_impl = sw_proto_default_impl(p, orig_req, args, nargs, line);
            sw_proto_case_default(p, receiver.w[0], SW_TAG_ENUM_BASE + ei,
                                  def_impl, receiver.w[1], argflat, narg,
                                  result_slots, nret, end, line);
            found++;
            continue;
        }
        SwFunc *impl = &en->methods[mi];
        if (impl->is_generic)
            impl = sw_generic_instantiate(p, &p->generics[impl->gen_index],
                                          args, nargs, line);
        int self_n = sw_type_nvals(p, en->type_id);
        if (req->is_mutating) {
            if (!impl->is_mutating)
                cf_die(line, "swift: enum '%s' method '%s' must be mutating",
                       en->name, req->name);
            sw_proto_case_mut_value(p, receiver.w[0], SW_TAG_ENUM_BASE + ei,
                                    impl, req->ret_type, receiver.w[1], self_n,
                                    argflat, narg, result_slots, nret,
                                    updated_ptr_slot, end, line);
        } else {
            sw_proto_case(p, receiver.w[0], SW_TAG_ENUM_BASE + ei,
                          impl, req->ret_type, receiver.w[1], self_n,
                          argflat, narg, result_slots, nret, end, line);
        }
        found++;
    }
    if (!found)
        cf_die(line, "swift: protocol '%s' has no conforming type", pr->name);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
    if (req->is_mutating) {
        uint16_t new_ptr = sw_read_slot(updated_ptr_slot);
        sw_write_slot(receiver.lv_var->slots[receiver.lv_off], receiver.w[0]);
        sw_write_slot(receiver.lv_var->slots[receiver.lv_off + 1], new_ptr);
    }
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = req->ret_type;
    out.n = nret;
    for (int i = 0; i < nret; i++) out.w[i] = sw_read_slot(result_slots[i]);
    sw_detach_return(p, req->ret_type, &out, line);
    return out;
}

static SwProtocol *sw_proto_default_for_type(SwiftParser *p, int type,
                                              const char *name, SwFunc **out) {
    if (type < 0) return NULL;
    int *protos = NULL;
    int nproto = 0;
    SwType *t = &p->types[type];
    if (t->kind == SW_T_CLASS) {
        protos = p->classes[t->ref].protos;
        nproto = p->classes[t->ref].nproto;
    } else if (t->kind == SW_T_STRUCT) {
        protos = p->structs[t->ref].protos;
        nproto = p->structs[t->ref].nproto;
    } else if (t->kind == SW_T_ENUM) {
        protos = p->enums[t->ref].protos;
        nproto = p->enums[t->ref].nproto;
    } else {
        return NULL;
    }
    for (int i = 0; i < nproto; i++) {
        SwProtocol *pr = &p->protocols[protos[i]];
        int mi = sw_protocol_method_index(pr, name);
        if (mi >= 0 && pr->methods[mi].has_default) {
            *out = &pr->methods[mi];
            return pr;
        }
    }
    return NULL;
}

static SwVal sw_concrete_proto_call(SwiftParser *p, SwProtocol *pr, SwFunc *req,
                                    SwVal self, int line) {
    if (req->is_mutating)
        cf_die(line, "swift: mutating default protocol methods are not in the S4d subset");
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    SwVal receiver;
    memset(&receiver, 0, sizeof(receiver));
    receiver.type = pr->type_id;
    receiver.n = 2;
    receiver.w[0] = sw_const(sw_type_tag(p, self.type));
    if (sw_is_class(p, self.type)) {
        if (self.n != 1) cf_die(line, "swift: malformed class value");
        receiver.w[1] = self.w[0];
    } else {
        int self_n = sw_type_nvals(p, self.type);
        if (self.n != self_n) cf_die(line, "swift: malformed value for default method");
        uint16_t box = sw_alloc_words(p, self_n, pr->name, line);
        uint8_t aux = sw_mem_aux_i64();
        for (int j = 0; j < self_n; j++)
            sw_node(OP_MEM_ST, 0, aux, box, WIRE_NONE, self.w[j], j * 8);
        receiver.w[1] = box;
    }
    return sw_proto_call(p, pr, req, receiver, args, nargs, line);
}

static SwVal sw_proto_get_property(SwiftParser *p, SwProtocol *pr, SwProtoProp *prop,
                                   SwVal receiver, int line) {
    if (receiver.n != 2 || !sw_is_protocol(p, receiver.type))
        cf_die(line, "swift: malformed protocol value");
    int n = sw_type_nvals(p, prop->type);
    if (n > SW_MAX_WIRES) cf_die(line, "swift: protocol property exceeds the wire limit");
    unsigned result_slots[SW_MAX_WIRES];
    for (int i = 0; i < n; i++) {
        result_slots[i] = sw_new_slot(p->core);
        sw_write_slot(result_slots[i], sw_const(0));
    }
    uint32_t end = cf_new_label(line);
    int pr_idx = (int)(pr - p->protocols);
    uint16_t tag_wire = receiver.w[0];
    uint16_t ptr = receiver.w[1];
    int found = 0;
    for (int ci = 0; ci < p->class_count; ci++) {
        SwClass *c = &p->classes[ci];
        bool conforms = false;
        for (int k = 0; k < c->nproto; k++)
            if (c->protos[k] == pr_idx) { conforms = true; break; }
        if (!conforms) continue;
        int fi = sw_class_field_index(c, prop->name);
        if (fi < 0)
            cf_die(line, "swift: class '%s' does not implement '%s.%s'",
                   c->name, pr->name, prop->name);
        uint32_t match = cf_new_label(line), next = cf_new_label(line);
        uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                               tag_wire, sw_const(SW_TAG_CLASS_BASE + ci), WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)match);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match);
        SwVal fv = sw_class_load_field(p, c, fi, ptr, line);
        for (int j = 0; j < n; j++) sw_write_slot(result_slots[j], fv.w[j]);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
        found++;
    }
    for (int si = 0; si < p->struct_count; si++) {
        SwStruct *sd = &p->structs[si];
        if (sd->is_tuple) continue;
        bool conforms = false;
        for (int k = 0; k < sd->nproto; k++)
            if (sd->protos[k] == pr_idx) { conforms = true; break; }
        if (!conforms) continue;
        int fi = -1;
        for (int k = 0; k < sd->nfields; k++)
            if (!strcmp(sd->fields[k].name, prop->name)) { fi = k; break; }
        if (fi < 0)
            cf_die(line, "swift: struct '%s' does not implement '%s.%s'",
                   sd->name, pr->name, prop->name);
        uint32_t match = cf_new_label(line), next = cf_new_label(line);
        uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                               tag_wire, sw_const(SW_TAG_STRUCT_BASE + si), WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)match);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match);
        uint8_t aux = sw_mem_aux_i64();
        for (int j = 0; j < n; j++) {
            uint16_t w = sw_node(OP_MEM_LD, FLAG_PURE, aux, ptr, WIRE_NONE,
                                 WIRE_NONE, (sd->field_off[fi] + j) * 8);
            sw_write_slot(result_slots[j], w);
        }
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
        found++;
    }
    if (!found)
        cf_die(line, "swift: protocol '%s' property '%s' has no conforming type",
               pr->name, prop->name);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = prop->type;
    out.n = n;
    for (int i = 0; i < n; i++) out.w[i] = sw_read_slot(result_slots[i]);
    return out;
}

static uint16_t sw_proto_set_property(SwiftParser *p, SwProtocol *pr, SwProtoProp *prop,
                                      SwVal receiver, SwVal value, int line) {
    if (receiver.n != 2 || !sw_is_protocol(p, receiver.type))
        cf_die(line, "swift: malformed protocol value");
    int n = sw_type_nvals(p, prop->type);
    if (value.n != n) cf_die(line, "swift: protocol property value has the wrong shape");
    value = sw_copy_aggregate_field(p, value, prop->type, line);
    unsigned ptr_slot = sw_new_slot(p->core);
    sw_write_slot(ptr_slot, receiver.w[1]);
    uint32_t end = cf_new_label(line);
    int pr_idx = (int)(pr - p->protocols);
    uint16_t tag_wire = receiver.w[0];
    uint16_t ptr = receiver.w[1];
    uint8_t aux = sw_mem_aux_i64();
    int found = 0;
    for (int ci = 0; ci < p->class_count; ci++) {
        SwClass *c = &p->classes[ci];
        bool conforms = false;
        for (int k = 0; k < c->nproto; k++)
            if (c->protos[k] == pr_idx) { conforms = true; break; }
        if (!conforms) continue;
        int fi = sw_class_field_index(c, prop->name);
        if (fi < 0)
            cf_die(line, "swift: class '%s' does not implement '%s.%s'",
                   c->name, pr->name, prop->name);
        uint32_t match = cf_new_label(line), next = cf_new_label(line);
        uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                               tag_wire, sw_const(SW_TAG_CLASS_BASE + ci), WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)match);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match);
        for (int j = 0; j < n; j++)
            sw_node(OP_MEM_ST, 0, aux, ptr, WIRE_NONE, value.w[j],
                    (c->field_off[fi] + j) * 8);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
        found++;
    }
    for (int si = 0; si < p->struct_count; si++) {
        SwStruct *sd = &p->structs[si];
        if (sd->is_tuple) continue;
        bool conforms = false;
        for (int k = 0; k < sd->nproto; k++)
            if (sd->protos[k] == pr_idx) { conforms = true; break; }
        if (!conforms) continue;
        int fi = -1;
        for (int k = 0; k < sd->nfields; k++)
            if (!strcmp(sd->fields[k].name, prop->name)) { fi = k; break; }
        if (fi < 0)
            cf_die(line, "swift: struct '%s' does not implement '%s.%s'",
                   sd->name, pr->name, prop->name);
        int self_n = sw_type_nvals(p, sd->type_id);
        uint32_t match = cf_new_label(line), next = cf_new_label(line);
        uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                               tag_wire, sw_const(SW_TAG_STRUCT_BASE + si), WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)match);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match);
        uint16_t words[SW_MAX_WIRES];
        for (int j = 0; j < self_n; j++)
            words[j] = sw_node(OP_MEM_LD, FLAG_PURE, aux, ptr, WIRE_NONE,
                               WIRE_NONE, j * 8);
        for (int j = 0; j < n; j++)
            words[sd->field_off[fi] + j] = value.w[j];
        uint16_t box = sw_alloc_words(p, self_n, sd->name, line);
        for (int j = 0; j < self_n; j++)
            sw_node(OP_MEM_ST, 0, aux, box, WIRE_NONE, words[j], j * 8);
        sw_write_slot(ptr_slot, box);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
        found++;
    }
    if (!found)
        cf_die(line, "swift: protocol '%s' property '%s' has no conforming type",
               pr->name, prop->name);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
    return sw_read_slot(ptr_slot);
}

static uint16_t sw_scalar(SwiftParser *p, SwVal v, const char *where, int line) {
    if (v.n != 1 || sw_is_struct(p, v.type))
        cf_die(line, "swift: %s requires a scalar value", where);
    if (sw_is_array(p, v.type))
        cf_die(line, "swift: %s cannot use an array value", where);
    if (sw_is_optional(p, v.type))
        cf_die(line, "swift: %s cannot use an optional value; unwrap it with ! or ??", where);
    return v.w[0];
}

static uint16_t sw_int_wire(SwiftParser *p, SwVal v, const char *where, int line) {
    if (v.n != 1 || sw_is_struct(p, v.type))
        cf_die(line, "swift: %s requires a scalar value", where);
    if (sw_is_array(p, v.type))
        cf_die(line, "swift: %s cannot use an array value", where);
    if (sw_is_optional(p, v.type))
        cf_die(line, "swift: %s cannot use an optional value; unwrap it with ! or ??", where);
    if (sw_is_bool(p, v.type))
        cf_die(line, "swift: %s requires an Int value", where);
    return v.w[0];
}

static void sw_actor_prepare_args(SwiftParser *p, SwActor *ac, SwFunc *f,
                                  SwVal *args, unsigned nargs, int line,
                                  uint16_t *flat) {
    int expected = f ? f->nparams : 0;
    if ((int)nargs != expected)
        cf_die(line, "swift: actor '%s' method expects %d arguments, got %u",
               ac->name, expected, nargs);
    for (unsigned i = 0; i < nargs; i++) {
        SwVal a = sw_convert(p, args[i], SW_TYPE_INT, line);
        flat[i] = sw_int_wire(p, a, "actor argument", line);
    }
}

static uint16_t sw_actor_roundtrip(SwiftParser *p, uint32_t mbox_off,
                                   int method_id, const uint16_t *flat,
                                   unsigned nargs, int line) {
    uint16_t token = sw_actor_next_token(p);
    sw_actor_send_request(p, mbox_off, method_id, token, flat, nargs, line);
    return sw_actor_await_token(p, token, line);
}

static void sw_actor_send_method(SwiftParser *p, SwActor *ac, int method_id,
                                 uint16_t handle, const uint16_t *flat,
                                 unsigned nargs, uint16_t token, int line) {
    uint32_t end = cf_new_label(line);
    for (int k = 0; k < ac->ninstances; k++) {
        uint32_t match = cf_new_label(line);
        uint32_t next = cf_new_label(line);
        uint16_t hk = sw_const(k);
        cf_ir_set_node_bits(hk, 64, false);
        uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                               handle, hk, WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)match);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match);
        sw_actor_send_request(p, ac->inst[k].mbox_off, method_id, token,
                              flat, nargs, line);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
    }
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
}

static SwVal sw_actor_construct(SwiftParser *p, SwActor *ac, int line) {
    if (!p->in_top_level)
        cf_die(line, "swift: actor construction is only supported at top level in the S5b subset");
    if (ac->next_construct >= ac->ninstances)
        cf_die(line, "swift: internal actor instance mismatch for '%s'", ac->name);
    int id = ac->next_construct++;
    uint32_t mbox = ac->inst[id].mbox_off;
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    SwFunc *init = ac->has_init ? &ac->init : NULL;
    uint16_t flat[64];
    sw_actor_prepare_args(p, ac, init, args, nargs, line, flat);
    (void)sw_actor_roundtrip(p, mbox, 0, flat, nargs, line);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = ac->type_id;
    out.n = 1;
    out.w[0] = sw_const(id);
    return out;
}

static SwVal sw_actor_call_method(SwiftParser *p, SwActor *ac, SwFunc *m,
                                  int mi, SwVal receiver, int line) {
    if (!p->in_top_level)
        cf_die(line, "swift: actor calls are only supported at top level in the S5b subset");
    if (receiver.n != 1)
        cf_die(line, "swift: malformed actor value");
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    uint16_t flat[64];
    sw_actor_prepare_args(p, ac, m, args, nargs, line, flat);
    uint16_t handle = sw_actor_norm(receiver.w[0], 64, false);
    if (ac->ninstances == 0)
        cf_die(line, "swift: actor '%s' has no constructed instances", ac->name);
    uint16_t token = sw_actor_next_token(p);
    sw_actor_send_method(p, ac, mi + 1, handle, flat, nargs, token, line);
    uint16_t ret = sw_actor_await_token(p, token, line);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = m->ret_type;
    out.n = 1;
    out.w[0] = ret;
    return out;
}

static uint16_t sw_bool_wire(SwiftParser *p, SwVal v, const char *where, int line) {
    if (v.n != 1 || sw_is_struct(p, v.type))
        cf_die(line, "swift: %s requires a Bool value", where);
    if (sw_is_array(p, v.type))
        cf_die(line, "swift: %s cannot use an array value", where);
    if (sw_is_optional(p, v.type))
        cf_die(line, "swift: %s cannot use an optional value; unwrap it with ! or ??", where);
    if (!sw_is_bool(p, v.type))
        cf_die(line, "swift: %s requires a Bool value", where);
    return v.w[0];
}

static uint16_t sw_cond(SwiftParser *p, SwVal v, int line) {
    if (v.n != 1 || sw_is_struct(p, v.type))
        cf_die(line, "swift: condition must be a Bool value");
    if (sw_is_array(p, v.type))
        cf_die(line, "swift: condition cannot be an array");
    if (sw_is_optional(p, v.type))
        cf_die(line, "swift: condition cannot be an optional; use 'if let' or unwrap it");
    if (!sw_is_bool(p, v.type))
        cf_die(line, "swift: condition must be a Bool value");
    return v.w[0];
}

static int sw_enum_case_index(SwiftParser *p, SwEnum *en, const char *name, int line) {
    (void)p;
    for (int i = 0; i < en->ncases; i++)
        if (!strcmp(en->cases[i].name, name)) return i;
    cf_die(line, "swift: enum '%s' has no case '%s'", en->name, name);
    return -1;
}

static SwVal sw_enum_value(SwiftParser *p, SwEnum *en, int ci, int line) {
    SwEnumCase *ec = &en->cases[ci];
    SwVal v;
    memset(&v, 0, sizeof(v));
    v.type = en->type_id;
    if (!en->has_payload) {
        v.n = 1;
        v.w[0] = sw_const(ec->value);
        return v;
    }
    v.n = 1 + en->payload_nvals;
    v.w[0] = sw_const(ec->value);
    for (int i = 0; i < en->payload_nvals; i++) v.w[1 + i] = sw_const(0);
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
        if (ec->nfields == 0)
            cf_die(line, "swift: enum case '%s' has no payload", ec->name);
        sw_next(&p->lex);
        int ai = 0;
        if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
            for (;;) {
                if (ai >= ec->nfields)
                    cf_die(line, "swift: too many payload values for '%s'", ec->name);
                SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
                if (p->lex.t.kind == SW_ID) {
                    sw_next(&p->lex);
                    if (!sw_accept_sym(p, ":")) {
                        p->lex.pos = save.pos;
                        p->lex.line = save.line;
                        p->lex.t = save.t;
                    }
                }
                SwVal arg = sw_expr(p, 1);
                arg = sw_convert(p, arg, ec->field_types[ai], line);
                int fn = sw_type_nvals(p, ec->field_types[ai]);
                if (arg.n != fn)
                    cf_die(line, "swift: enum payload has the wrong shape");
                arg = sw_copy_aggregate_field(p, arg, ec->field_types[ai], line);
                for (int j = 0; j < fn; j++)
                    v.w[1 + ec->field_off[ai] + j] = arg.w[j];
                ai++;
                if (!sw_accept_sym(p, ",")) break;
            }
        }
        sw_expect_sym(p, ")");
        if (ai != ec->nfields)
            cf_die(line, "swift: case '%s' expects %d payload value(s), got %d",
                   ec->name, ec->nfields, ai);
    } else if (ec->nfields > 0) {
        cf_die(line, "swift: case '%s' requires %d payload value(s)",
               ec->name, ec->nfields);
    }
    return v;
}

static uint16_t sw_range_bound(SwiftParser *p, SwVal range, int index,
                              const char *what, int line) {
    if (range.n != 2)
        cf_die(line, "swift: malformed range value");
    SwVal bound;
    memset(&bound, 0, sizeof(bound));
    bound.type = SW_TYPE_INT;
    bound.n = 1;
    bound.w[0] = range.w[index];
    return sw_int_wire(p, bound, what, line);
}

static void sw_array_slice_copy(SwiftParser *p, uint16_t dest, uint16_t src,
                                   uint16_t start, uint16_t count, int line) {
    unsigned idx_slot = sw_new_slot(p->core);
    sw_write_slot(idx_slot, sw_const(0));
    uint32_t loop = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t idx = sw_read_slot(idx_slot);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                            idx, count, WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t src_idx = sw_node(OP_ADD, FLAG_PURE, 0, start, idx,
                               WIRE_NONE, 0);
    uint16_t src_addr = sw_array_elem_addr(p, src, src_idx, line);
    uint16_t word = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), src_addr,
                            WIRE_NONE, WIRE_NONE, 0);
    uint16_t dst_addr = sw_array_elem_addr(p, dest, idx, line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dst_addr, WIRE_NONE, word, 0);
    uint16_t next = sw_node(OP_ADD, FLAG_PURE, 0, idx, sw_const(1),
                            WIRE_NONE, 0);
    sw_write_slot(idx_slot, next);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
}

static SwVal sw_array_slice(SwiftParser *p, SwVal array, SwVal range, int line) {
    if (!sw_is_array(p, array.type) || !sw_is_range(p, range.type))
        cf_die(line, "swift: malformed array slice");
    if (array.n != 2 || range.n != 2)
        cf_die(line, "swift: malformed array slice value");
    int inclusive = p->types[range.type].inner != 0;
    uint16_t start = sw_range_bound(p, range, 0, "slice start", line);
    uint16_t end = sw_range_bound(p, range, 1, "slice end", line);
    uint16_t count = sw_node(OP_SUB, FLAG_PURE, 0, end, start, WIRE_NONE, 0);
    if (inclusive)
        count = sw_node(OP_ADD, FLAG_PURE, 0, count, sw_const(1),
                        WIRE_NONE, 0);
    long long lo, hi, n;
    int have_bounds = sw_const_eval(start, &lo, 0) && sw_const_eval(end, &hi, 0);
    int capacity = p->types[array.type].inner;
    if (have_bounds && capacity > 0) {
        if (inclusive) {
            if (lo < 0 || hi < lo - 1 || hi >= capacity)
                cf_die(line, "swift: constant array slice is out of bounds");
        } else {
            if (lo < 0 || hi < lo || hi > capacity)
                cf_die(line, "swift: constant array slice is out of bounds");
        }
    }
    if (sw_const_eval(count, &n, 0) && (n < 0 || n > SW_MAX_ARRAY))
        cf_die(line, "swift: array slice result exceeds the %d-element limit",
               SW_MAX_ARRAY);
    uint32_t off = sw_array_alloc_site(p, SW_MAX_ARRAY, "array slice", line);
    uint16_t dest = sw_glob_addr(off);
    sw_array_slice_copy(p, dest, array.w[0], start, count, line);
    int type = sw_type_intern(p, SW_T_ARRAY, SW_TYPE_INT, 0);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = type;
    out.n = 2;
    out.w[0] = dest;
    out.w[1] = count;
    return out;
}

static SwVal sw_array_literal(SwiftParser *p) {
    int line = p->lex.t.line;
    if (p->in_actor_method)
        cf_die(line, "swift: arrays in actor methods are not in the S6a subset");
    if (sw_actor_total_instances(p) > 0)
        cf_die(line, "swift: arrays and actors in one program are not in the S6a subset");
    sw_next(&p->lex);                       /* [ */
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "]"))
        cf_die(line, "swift: empty array literals are not in the S6a subset");
    SwVal items[SW_MAX_ARRAY];
    int n = 0;
    for (;;) {
        if (n == SW_MAX_ARRAY)
            cf_die(line, "swift: array literal exceeds the %d-element limit",
                   SW_MAX_ARRAY);
        SwVal item = sw_expr(p, 1);
        items[n++] = sw_convert(p, item, SW_TYPE_INT, line);
        if (!sw_accept_sym(p, ",")) break;
    }
    sw_expect_sym(p, "]");
    int type = sw_type_intern(p, SW_T_ARRAY, SW_TYPE_INT, n);
    uint32_t off = sw_array_alloc_site(p, n, "array literal", line);
    uint16_t base = sw_glob_addr(off);
    uint8_t aux = sw_mem_aux_i64();
    for (int i = 0; i < n; i++) {
        uint16_t word = sw_int_wire(p, items[i], "array literal element", line);
        sw_node(OP_MEM_ST, 0, aux, base, WIRE_NONE, word, i * 8);
    }
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = type;
    out.n = 2;
    out.w[0] = base;
    out.w[1] = sw_const(n);
    return out;
}

/* --- S6e: array members and methods on mutable arrays --------------------- */

static SwVal sw_void_value(void) {
    SwVal v;
    memset(&v, 0, sizeof(v));
    v.type = SW_TYPE_VOID;
    v.n = 1;
    v.w[0] = sw_const(0);
    return v;
}

static uint16_t sw_field_arena_alloc_words(SwiftParser *p, uint16_t words,
                                            int line) {
    (void)line;
    sw_ensure_field_arena(p);
    uint8_t aux = sw_mem_aux_i64();
    uint16_t counter = sw_glob_addr(p->field_arena_off);
    uint16_t used = sw_node(OP_MEM_LD, FLAG_PURE, aux, counter, WIRE_NONE,
                            WIRE_NONE, 0);
    uint16_t bytes = sw_node(OP_SHL_IMM, FLAG_PURE, 3, words, WIRE_NONE,
                             WIRE_NONE, 0);
    cf_ir_set_node_bits(bytes, 64, true);
    uint16_t next = sw_node(OP_ADD, FLAG_PURE, 0, used, bytes, WIRE_NONE, 0);
    sw_node(OP_MEM_ST, 0, aux, counter, WIRE_NONE, next, 0);
    uint16_t region = sw_node(OP_ADD_IMM, FLAG_PURE, 0, counter, WIRE_NONE,
                              WIRE_NONE, 8);
    return sw_node(OP_ADD, FLAG_PURE, 0, region, used, WIRE_NONE, 0);
}

static void sw_array_forget_capacity(SwiftParser *p, SwVar *v);

typedef struct {
    SwVal lv;
    SwVar tmp;
    SwVar *var;
    int cow;
} SwArrayMut;

/* S12: array field/optional receivers get a private writable field-arena
 * block holding the current elements; mutating methods run on that copy and
 * write its pointer/count back to the lvalue. Direct local variables keep
 * their private in-place storage. */
static void sw_array_receiver_ok(SwiftParser *p, SwVal v, const char *name,
                                 int line, SwArrayMut *m) {
    memset(m, 0, sizeof(*m));
    if (v.n != 2) cf_die(line, "swift: malformed array value");
    if (!sw_is_array(p, v.type))
        cf_die(line, "swift: array method '%s' requires an array value", name);
    if (!sw_lv_valid(v))
        cf_die(line, "swift: array method '%s' requires an array variable in "
               "the S6e subset", name);
    if (p->in_value_method && !p->in_mutating_method && v.lv_var &&
        !strcmp(v.lv_var->name, "self"))
        cf_die(line, "swift: mutating self in struct/enum methods requires 'mutating'");
    if (sw_lv_direct_local(p, v) && sw_is_array(p, v.lv_var->type)) {
        m->lv = v;
        m->var = v.lv_var;
        m->cow = 0;
        sw_array_forget_capacity(p, m->var);
        return;
    }
    m->lv = v;
    m->cow = 1;
    memset(&m->tmp, 0, sizeof(m->tmp));
    m->tmp.type = v.type;
    m->tmp.n = 2;
    m->tmp.slots[0] = sw_new_slot(p->core);
    m->tmp.slots[1] = sw_new_slot(p->core);
    uint16_t count = v.w[1];
    uint16_t words = sw_node(OP_ADD, FLAG_PURE, 0, count, sw_const(1),
                             WIRE_NONE, 0);
    uint16_t dst = sw_field_arena_alloc_words(p, words, line);
    sw_array_copy_dynamic(p, dst, v.w[0], count, line);
    sw_write_slot(m->tmp.slots[0], dst);
    sw_write_slot(m->tmp.slots[1], count);
    m->var = &m->tmp;
}

static void sw_array_mut_commit(SwiftParser *p, SwArrayMut *m, int line) {
    if (!m->cow) return;
    SwVal updated;
    memset(&updated, 0, sizeof(updated));
    updated.type = m->lv.type;
    updated.n = 2;
    updated.w[0] = sw_read_slot(m->tmp.slots[0]);
    updated.w[1] = sw_read_slot(m->tmp.slots[1]);
    sw_lv_store_wires(p, m->lv, updated, line);
}

/* S12: element assignment through a field or optional aggregate lvalue uses
 * the same private field-arena copy as the mutating array methods. */
static void sw_array_assign_lvalue(SwiftParser *p, SwVal recv, SwVal index,
                                   SwVal value, int line) {
    if (recv.n != 2 || !sw_is_array(p, recv.type))
        cf_die(line, "swift: subscript requires an array value");
    if (!sw_lv_valid(recv))
        cf_die(line, "swift: array subscript assignment requires a variable or field");
    index = sw_convert(p, index, SW_TYPE_INT, line);
    value = sw_convert(p, value, SW_TYPE_INT, line);
    uint16_t iw = sw_int_wire(p, index, "array subscript", line);
    uint16_t vw = sw_int_wire(p, value, "array element", line);
    int capacity = p->types[recv.type].inner;
    sw_array_check_index(p, capacity, index, line);
    if (sw_lv_direct_local(p, recv) && sw_is_array(p, recv.lv_var->type)) {
        uint16_t base = sw_read_slot(recv.lv_var->slots[0]);
        uint16_t addr = sw_array_elem_addr(p, base, iw, line);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), addr, WIRE_NONE, vw, 0);
        return;
    }
    uint16_t count = recv.w[1];
    uint16_t words = sw_node(OP_ADD, FLAG_PURE, 0, count, sw_const(1),
                             WIRE_NONE, 0);
    uint16_t base = sw_field_arena_alloc_words(p, words, line);
    sw_array_copy_dynamic(p, base, recv.w[0], count, line);
    uint16_t addr = sw_array_elem_addr(p, base, iw, line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), addr, WIRE_NONE, vw, 0);
    SwVal updated;
    memset(&updated, 0, sizeof(updated));
    updated.type = recv.type;
    updated.n = 2;
    updated.w[0] = base;
    updated.w[1] = count;
    sw_lv_store_wires(p, recv, updated, line);
}

/* A count-changing method invalidates the literal capacity as a static bound
 * for later constant indices and slices. */
static void sw_array_forget_capacity(SwiftParser *p, SwVar *v) {
    if (p->types[v->type].inner != 0)
        v->type = sw_type_intern(p, SW_T_ARRAY, SW_TYPE_INT, 0);
}

static SwVal sw_array_is_empty(SwiftParser *p, SwVal v, int line) {
    (void)p;
    if (v.n != 2) cf_die(line, "swift: malformed array value");
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_BOOL;
    out.n = 1;
    out.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, v.w[1],
                       sw_const(0), WIRE_NONE, 0);
    return out;
}

/* `first`/`last` are Int?; the payload load sits in a branch so an empty
 * array never forms a negative element address. */
static SwVal sw_array_first_last(SwiftParser *p, SwVal v, int last, int line) {
    if (v.n != 2) cf_die(line, "swift: malformed array value");
    int opt = sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_INT);
    unsigned slot = sw_new_slot(p->core);
    sw_write_slot(slot, sw_const(0));
    uint16_t has = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, v.w[1],
                           sw_const(0), WIRE_NONE, 0);
    uint32_t body = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, has, WIRE_NONE, WIRE_NONE, (int32_t)body);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)body);
    uint16_t idx = last ? sw_node(OP_SUB, FLAG_PURE, 0, v.w[1], sw_const(1),
                                  WIRE_NONE, 0) : sw_const(0);
    uint16_t addr = sw_array_elem_addr(p, v.w[0], idx, line);
    uint16_t word = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr,
                            WIRE_NONE, WIRE_NONE, 0);
    sw_write_slot(slot, word);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = opt;
    out.n = 2;
    out.w[0] = has;
    out.w[1] = sw_read_slot(slot);
    return out;
}

static SwVal sw_array_contains(SwiftParser *p, SwVal v, int line) {
    if (v.n != 2) cf_die(line, "swift: malformed array value");
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    if (nargs != 1)
        cf_die(line, "swift: 'contains' expects 1 argument, got %u", nargs);
    SwVal needle = sw_convert(p, args[0], SW_TYPE_INT, line);
    uint16_t want = sw_int_wire(p, needle, "array contains", line);

    unsigned idx_slot = sw_new_slot(p->core);
    unsigned found_slot = sw_new_slot(p->core);
    sw_write_slot(idx_slot, sw_const(0));
    sw_write_slot(found_slot, sw_const(0));
    uint32_t loop = cf_new_label(line);
    uint32_t body = cf_new_label(line);
    uint32_t hit = cf_new_label(line);
    uint32_t next = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t idx = sw_read_slot(idx_slot);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, idx,
                            v.w[1], WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)body);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)body);
    uint16_t addr = sw_array_elem_addr(p, v.w[0], idx, line);
    uint16_t word = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr,
                            WIRE_NONE, WIRE_NONE, 0);
    uint16_t eq = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, word, want,
                          WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, eq, WIRE_NONE, WIRE_NONE, (int32_t)hit);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
    uint16_t inc = sw_node(OP_ADD, FLAG_PURE, 0, idx, sw_const(1),
                           WIRE_NONE, 0);
    sw_write_slot(idx_slot, inc);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)hit);
    sw_write_slot(found_slot, sw_const(1));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_BOOL;
    out.n = 1;
    out.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                       sw_read_slot(found_slot), sw_const(0), WIRE_NONE, 0);
    return out;
}

static SwVal sw_array_append(SwiftParser *p, SwVal v, int line) {
    SwArrayMut m;
    sw_array_receiver_ok(p, v, "append", line, &m);
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    if (nargs != 1)
        cf_die(line, "swift: 'append' expects 1 argument, got %u", nargs);
    SwVal item = sw_convert(p, args[0], SW_TYPE_INT, line);
    uint16_t word = sw_int_wire(p, item, "append element", line);
    SwVar *var = m.var;
    uint16_t base = sw_read_slot(var->slots[0]);
    uint16_t count = sw_read_slot(var->slots[1]);
    uint32_t body = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    uint16_t room = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, count,
                            sw_const(SW_MAX_ARRAY), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, room, WIRE_NONE, WIRE_NONE, (int32_t)body);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)body);
    uint16_t addr = sw_array_elem_addr(p, base, count, line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), addr, WIRE_NONE, word, 0);
    sw_write_slot(var->slots[1], sw_node(OP_ADD, FLAG_PURE, 0, count,
                                         sw_const(1), WIRE_NONE, 0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_array_mut_commit(p, &m, line);
    return sw_void_value();
}

static SwVal sw_array_remove_last(SwiftParser *p, SwVal v, int line) {
    SwArrayMut m;
    sw_array_receiver_ok(p, v, "removeLast", line, &m);
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    if (nargs != 0)
        cf_die(line, "swift: 'removeLast' expects no arguments, got %u", nargs);
    SwVar *var = m.var;
    unsigned slot = sw_new_slot(p->core);
    sw_write_slot(slot, sw_const(0));
    uint16_t base = sw_read_slot(var->slots[0]);
    uint16_t count = sw_read_slot(var->slots[1]);
    uint16_t has = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, count,
                           sw_const(0), WIRE_NONE, 0);
    uint32_t body = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, has, WIRE_NONE, WIRE_NONE, (int32_t)body);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)body);
    uint16_t next_count = sw_node(OP_SUB, FLAG_PURE, 0, count, sw_const(1),
                                  WIRE_NONE, 0);
    uint16_t addr = sw_array_elem_addr(p, base, next_count, line);
    uint16_t word = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr,
                            WIRE_NONE, WIRE_NONE, 0);
    sw_write_slot(slot, word);
    sw_write_slot(var->slots[1], next_count);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_array_mut_commit(p, &m, line);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_INT;
    out.n = 1;
    out.w[0] = sw_read_slot(slot);
    return out;
}

static SwVal sw_array_insert(SwiftParser *p, SwVal v, int line) {
    SwArrayMut m;
    sw_array_receiver_ok(p, v, "insert", line, &m);
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    if (nargs != 2)
        cf_die(line, "swift: 'insert' expects 2 arguments, got %u", nargs);
    SwVal item = sw_convert(p, args[0], SW_TYPE_INT, line);
    uint16_t word = sw_int_wire(p, item, "insert element", line);
    SwVal pos = sw_convert(p, args[1], SW_TYPE_INT, line);
    uint16_t idx = sw_int_wire(p, pos, "insert index", line);
    SwVar *var = m.var;
    uint16_t base = sw_read_slot(var->slots[0]);
    uint16_t count = sw_read_slot(var->slots[1]);
    uint32_t shift = cf_new_label(line);
    uint32_t store = cf_new_label(line);
    uint32_t loop = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    uint16_t neg = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, idx,
                           sw_const(0), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, neg, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t over = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, idx,
                            count, WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, over, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t full = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, count,
                            sw_const(SW_MAX_ARRAY), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, full, WIRE_NONE, WIRE_NONE, (int32_t)done);
    unsigned j_slot = sw_new_slot(p->core);
    sw_write_slot(j_slot, count);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t j = sw_read_slot(j_slot);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, j, idx,
                            WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)shift);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)store);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)shift);
    uint16_t prev = sw_node(OP_SUB, FLAG_PURE, 0, j, sw_const(1),
                            WIRE_NONE, 0);
    uint16_t prev_addr = sw_array_elem_addr(p, base, prev, line);
    uint16_t moved = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), prev_addr,
                             WIRE_NONE, WIRE_NONE, 0);
    uint16_t dst = sw_array_elem_addr(p, base, j, line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dst, WIRE_NONE, moved, 0);
    sw_write_slot(j_slot, prev);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)store);
    uint16_t at = sw_array_elem_addr(p, base, idx, line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), at, WIRE_NONE, word, 0);
    sw_write_slot(var->slots[1], sw_node(OP_ADD, FLAG_PURE, 0, count,
                                         sw_const(1), WIRE_NONE, 0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_array_mut_commit(p, &m, line);
    return sw_void_value();
}

static SwVal sw_array_remove_at(SwiftParser *p, SwVal v, int line) {
    SwArrayMut m;
    sw_array_receiver_ok(p, v, "remove", line, &m);
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    if (nargs != 1)
        cf_die(line, "swift: 'remove(at:)' expects 1 argument, got %u", nargs);
    SwVal pos = sw_convert(p, args[0], SW_TYPE_INT, line);
    uint16_t idx = sw_int_wire(p, pos, "remove index", line);
    SwVar *var = m.var;
    uint16_t base = sw_read_slot(var->slots[0]);
    uint16_t count = sw_read_slot(var->slots[1]);
    unsigned slot = sw_new_slot(p->core);
    sw_write_slot(slot, sw_const(0));
    uint32_t body = cf_new_label(line);
    uint32_t loop = cf_new_label(line);
    uint32_t trim = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    uint16_t neg = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, idx,
                           sw_const(0), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, neg, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t over = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, idx,
                            count, WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, over, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t ra = sw_array_elem_addr(p, base, idx, line);
    uint16_t removed = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), ra,
                               WIRE_NONE, WIRE_NONE, 0);
    sw_write_slot(slot, removed);
    unsigned j_slot = sw_new_slot(p->core);
    sw_write_slot(j_slot, idx);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t j = sw_read_slot(j_slot);
    uint16_t nextj = sw_node(OP_ADD, FLAG_PURE, 0, j, sw_const(1),
                             WIRE_NONE, 0);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nextj,
                            count, WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)body);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)trim);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)body);
    uint16_t src_addr = sw_array_elem_addr(p, base, nextj, line);
    uint16_t word = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), src_addr,
                            WIRE_NONE, WIRE_NONE, 0);
    uint16_t dst_addr = sw_array_elem_addr(p, base, j, line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dst_addr, WIRE_NONE, word, 0);
    sw_write_slot(j_slot, nextj);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)trim);
    sw_write_slot(var->slots[1], sw_node(OP_SUB, FLAG_PURE, 0, count,
                                         sw_const(1), WIRE_NONE, 0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_array_mut_commit(p, &m, line);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_INT;
    out.n = 1;
    out.w[0] = sw_read_slot(slot);
    return out;
}

static SwVal sw_array_remove_all(SwiftParser *p, SwVal v, int line) {
    SwArrayMut m;
    sw_array_receiver_ok(p, v, "removeAll", line, &m);
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    if (nargs != 0)
        cf_die(line, "swift: 'removeAll' expects no arguments, got %u", nargs);
    sw_write_slot(m.var->slots[1], sw_const(0));
    sw_array_mut_commit(p, &m, line);
    return sw_void_value();
}

static SwVal sw_array_method_call(SwiftParser *p, SwVal v, const char *name,
                                  int line) {
    if (!strcmp(name, "append")) return sw_array_append(p, v, line);
    if (!strcmp(name, "removeLast")) return sw_array_remove_last(p, v, line);
    if (!strcmp(name, "insert")) return sw_array_insert(p, v, line);
    if (!strcmp(name, "remove")) return sw_array_remove_at(p, v, line);
    if (!strcmp(name, "removeAll")) return sw_array_remove_all(p, v, line);
    if (!strcmp(name, "contains")) return sw_array_contains(p, v, line);
    cf_die(line, "swift: array method '%s' is not in the S6e subset", name);
    return (SwVal){0};
}

/* --- S7a: bounded String values ------------------------------------------ */

static uint32_t sw_string_alloc_site(SwiftParser *p, int capacity,
                                     const char *what, int line) {
    if (capacity < 1) capacity = 1;
    if (capacity > SW_MAX_STRING)
        cf_die(line, "swift: %s exceeds the %d-character limit", what,
               SW_MAX_STRING);
    char name[64];
    snprintf(name, sizeof(name), "__cf_swift_string_%d", p->string_site_count++);
    return sw_global_alloc(p, name, (uint32_t)capacity * 8u, 8,
                           (CType){.base = TY_I64});
}

/* One character per 64-bit word, like the bounded array representation. */
static SwVal sw_string_value(SwiftParser *p, const char *text, int len,
                             int line) {
    uint32_t off = sw_string_alloc_site(p, len, "string literal", line);
    uint16_t base = sw_glob_addr(off);
    uint8_t aux = sw_mem_aux_i64();
    for (int i = 0; i < len; i++)
        sw_node(OP_MEM_ST, 0, aux, base, WIRE_NONE,
                sw_const((unsigned char)text[i]), i * 8);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_STRING;
    out.n = 2;
    out.w[0] = base;
    out.w[1] = sw_const(len);
    return out;
}

static void sw_string_store(SwiftParser *p, SwVar *v, SwVal value, int line) {
    uint16_t dest = sw_read_slot(v->slots[0]);
    sw_write_slot(v->slots[1], value.w[1]);
    sw_array_copy_dynamic(p, dest, value.w[0], value.w[1], line);
}

/* Concatenation clamps to the physical 64-character storage; a constant
 * overflow is diagnosed instead. */
static SwVal sw_string_concat(SwiftParser *p, SwVal a, SwVal b, int line) {
    if (a.n != 2 || b.n != 2) cf_die(line, "swift: malformed String value");
    long long alen, blen;
    if (sw_const_eval(a.w[1], &alen, 0) && sw_const_eval(b.w[1], &blen, 0) &&
        alen + blen > SW_MAX_STRING)
        cf_die(line, "swift: constant string concatenation exceeds the "
               "%d-character limit", SW_MAX_STRING);
    uint32_t off = sw_string_alloc_site(p, SW_MAX_STRING,
                                        "string concatenation", line);
    uint16_t dst = sw_glob_addr(off);
    sw_array_copy_dynamic(p, dst, a.w[0], a.w[1], line);
    uint16_t room = sw_node(OP_SUB, FLAG_PURE, 0, sw_const(SW_MAX_STRING),
                            a.w[1], WIRE_NONE, 0);
    unsigned take_slot = sw_new_slot(p->core);
    sw_write_slot(take_slot, b.w[1]);
    uint32_t fit = cf_new_label(line);
    uint32_t after = cf_new_label(line);
    uint16_t over = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, b.w[1],
                            room, WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, over, WIRE_NONE, WIRE_NONE, (int32_t)fit);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)after);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)fit);
    sw_write_slot(take_slot, room);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)after);
    uint16_t take = sw_read_slot(take_slot);
    uint16_t dst2 = sw_array_elem_addr(p, dst, a.w[1], line);
    sw_array_copy_dynamic(p, dst2, b.w[0], take, line);
    uint16_t len = sw_node(OP_ADD, FLAG_PURE, 0, a.w[1], take, WIRE_NONE, 0);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_STRING;
    out.n = 2;
    out.w[0] = dst;
    out.w[1] = len;
    return out;
}

/* S7d: decimal formatting for interpolation and String(Int). Digits are
 * written backwards into a 64-character buffer, then the returned value
 * points at the first character. Unsigned div/mod keeps Int.min correct. */
static SwVal sw_int_to_string(SwiftParser *p, uint16_t value, int line) {
    uint32_t off = sw_string_alloc_site(p, SW_MAX_STRING, "integer formatting",
                                        line);
    uint16_t base = sw_glob_addr(off);
    uint8_t aux = sw_mem_aux_i64();
    unsigned pos_slot = sw_new_slot(p->core);
    unsigned tmp_slot = sw_new_slot(p->core);
    unsigned neg_slot = sw_new_slot(p->core);
    sw_write_slot(pos_slot, sw_const(SW_MAX_STRING));
    uint16_t zero = sw_const(0);
    uint16_t neg = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, value, zero,
                           WIRE_NONE, 0);
    uint16_t negated = sw_node(OP_SUB, FLAG_PURE, 0, zero, value, WIRE_NONE, 0);
    uint16_t mag = sw_node(OP_MUX, FLAG_PURE, 0, negated, value, neg, 0);
    sw_write_slot(neg_slot, neg);
    sw_write_slot(tmp_slot, mag);
    uint32_t loop = cf_new_label(line);
    uint32_t sign_lbl = cf_new_label(line);
    uint32_t no_sign = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t tmp = sw_read_slot(tmp_slot);
    uint16_t pos = sw_node(OP_SUB, FLAG_PURE, 0, sw_read_slot(pos_slot),
                           sw_const(1), WIRE_NONE, 0);
    sw_write_slot(pos_slot, pos);
    uint16_t digit = sw_node(OP_UMOD, FLAG_PURE, 0, tmp, sw_const(10),
                             WIRE_NONE, 0);
    uint16_t next_tmp = sw_node(OP_UDIV, FLAG_PURE, 0, tmp, sw_const(10),
                                WIRE_NONE, 0);
    sw_write_slot(tmp_slot, next_tmp);
    uint16_t ch = sw_node(OP_ADD, FLAG_PURE, 0, digit, sw_const('0'),
                          WIRE_NONE, 0);
    uint16_t addr = sw_array_elem_addr(p, base, pos, line);
    sw_node(OP_MEM_ST, 0, aux, addr, WIRE_NONE, ch, 0);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, next_tmp,
                            zero, WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)loop);

    uint16_t isneg = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                             sw_read_slot(neg_slot), zero, WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, isneg, WIRE_NONE, WIRE_NONE, (int32_t)sign_lbl);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)no_sign);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)sign_lbl);
    uint16_t pos2 = sw_node(OP_SUB, FLAG_PURE, 0, sw_read_slot(pos_slot),
                            sw_const(1), WIRE_NONE, 0);
    sw_write_slot(pos_slot, pos2);
    uint16_t sign_addr = sw_array_elem_addr(p, base, pos2, line);
    sw_node(OP_MEM_ST, 0, aux, sign_addr, WIRE_NONE, sw_const('-'), 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)no_sign);

    uint16_t final_pos = sw_read_slot(pos_slot);
    uint16_t len = sw_node(OP_SUB, FLAG_PURE, 0, sw_const(SW_MAX_STRING),
                           final_pos, WIRE_NONE, 0);
    uint16_t ptr = sw_array_elem_addr(p, base, final_pos, line);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_STRING;
    out.n = 2;
    out.w[0] = ptr;
    out.w[1] = len;
    return out;
}

static SwVal sw_stringify(SwiftParser *p, SwVal v, int line) {
    if (sw_is_string(p, v.type))
        return sw_convert(p, v, SW_TYPE_STRING, line);
    if (v.type == SW_TYPE_INT) {
        uint16_t w = sw_int_wire(p, v, "string interpolation", line);
        return sw_int_to_string(p, w, line);
    }
    cf_die(line, "swift: string interpolation supports Int and String only in "
           "the S7d subset");
    return (SwVal){0};
}

/* Interpolated literals are the concatenation of their literal chunks and
 * each interpolated expression; the lexer leaves l->pos after '\(' or ')'
 * so the parser can lex the expression normally and resume the string. */
static SwVal sw_string_literal_expr(SwiftParser *p, SwToken tok) {
    int line = tok.line;
    if (!tok.interp) {
        sw_next(&p->lex);
        return sw_string_value(p, tok.text, (int)tok.value, line);
    }
    /* The lexer tokenized the whole literal as one token so skipping passes
     * stay in sync; re-scan its chunks from the first content character. */
    p->lex.pos = tok.raw_pos;
    p->lex.line = line;
    SwToken cur;
    memset(&cur, 0, sizeof(cur));
    cur.line = line;
    sw_lex_string_chunk(&p->lex, &cur);
    SwVal acc = sw_string_value(p, cur.text, (int)cur.value, cur.line);
    for (;;) {
        sw_next(&p->lex);
        SwVal ev = sw_expr(p, 1);
        SwVal piece = sw_stringify(p, ev, cur.line);
        acc = sw_string_concat(p, acc, piece, cur.line);
        if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")")))
            cf_die(cur.line, "swift: expected ')' after string interpolation");
        SwToken cont;
        memset(&cont, 0, sizeof(cont));
        cont.line = p->lex.line;
        sw_lex_string_chunk(&p->lex, &cont);
        SwVal chunk = sw_string_value(p, cont.text, (int)cont.value, cont.line);
        acc = sw_string_concat(p, acc, chunk, cont.line);
        if (!cont.interp) {
            sw_next(&p->lex);
            return acc;
        }
        cur = cont;
    }
}

/* Lexicographic comparison (ASCII bytes): -1, 0 or 1. */
static uint16_t sw_string_cmp(SwiftParser *p, SwVal a, SwVal b, int line) {
    unsigned i_slot = sw_new_slot(p->core);
    unsigned cmp_slot = sw_new_slot(p->core);
    sw_write_slot(i_slot, sw_const(0));
    sw_write_slot(cmp_slot, sw_const(0));
    uint32_t loop = cf_new_label(line);
    uint32_t next = cf_new_label(line);
    uint32_t differ = cf_new_label(line);
    uint32_t lens = cf_new_label(line);
    uint32_t neg = cf_new_label(line);
    uint32_t pos = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    uint8_t aux = sw_mem_aux_i64();

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t i = sw_read_slot(i_slot);
    uint16_t in_a = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, a.w[1],
                            WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, in_a, WIRE_NONE, WIRE_NONE, (int32_t)lens);
    uint16_t in_b = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, b.w[1],
                            WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, in_b, WIRE_NONE, WIRE_NONE, (int32_t)lens);
    uint16_t a_addr = sw_array_elem_addr(p, a.w[0], i, line);
    uint16_t ca = sw_node(OP_MEM_LD, FLAG_PURE, aux, a_addr, WIRE_NONE,
                          WIRE_NONE, 0);
    uint16_t b_addr = sw_array_elem_addr(p, b.w[0], i, line);
    uint16_t cb = sw_node(OP_MEM_LD, FLAG_PURE, aux, b_addr, WIRE_NONE,
                          WIRE_NONE, 0);
    uint16_t eq = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ca, cb,
                          WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, eq, WIRE_NONE, WIRE_NONE, (int32_t)next);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)differ);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
    uint16_t inc = sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0);
    sw_write_slot(i_slot, inc);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)differ);
    uint16_t lt = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, ca, cb,
                          WIRE_NONE, 0);
    sw_write_slot(cmp_slot, sw_node(OP_MUX, FLAG_PURE, 0, sw_const(-1),
                                    sw_const(1), lt, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lens);
    uint16_t a_shorter = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                                 a.w[1], b.w[1], WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, a_shorter, WIRE_NONE, WIRE_NONE, (int32_t)neg);
    uint16_t a_longer = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT,
                                a.w[1], b.w[1], WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, a_longer, WIRE_NONE, WIRE_NONE, (int32_t)pos);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)neg);
    sw_write_slot(cmp_slot, sw_const(-1));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)pos);
    sw_write_slot(cmp_slot, sw_const(1));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    return sw_read_slot(cmp_slot);
}

static SwVal sw_string_compare(SwiftParser *p, SwVal a, SwVal b,
                               const char *op, int line) {
    uint16_t cmp = sw_string_cmp(p, a, b, line);
    uint8_t cc = CC_EQ;
    if (!strcmp(op, "==")) cc = CC_EQ;
    else if (!strcmp(op, "!=")) cc = CC_NE;
    else if (!strcmp(op, "<")) cc = CC_LT;
    else if (!strcmp(op, "<=")) cc = CC_LE;
    else if (!strcmp(op, ">")) cc = CC_GT;
    else if (!strcmp(op, ">=")) cc = CC_GE;
    else cf_die(line, "swift: operator '%s' is not supported for String in the "
                 "S7a subset", op);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_BOOL;
    out.n = 1;
    out.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, cmp, sw_const(0),
                       WIRE_NONE, 0);
    return out;
}

/* S11a: element-wise equality for optional [Int] comparisons. */
static uint16_t sw_array_equal_wire(SwiftParser *p, SwVal a, SwVal b, int line) {
    if (a.n != 2 || b.n != 2) cf_die(line, "swift: malformed array value");
    unsigned res_slot = sw_new_slot(p->core);
    unsigned i_slot = sw_new_slot(p->core);
    sw_write_slot(res_slot, sw_const(0));
    uint32_t loop = cf_new_label(line);
    uint32_t differ = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    uint16_t count_eq = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                a.w[1], b.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, count_eq, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_write_slot(res_slot, sw_const(1));
    sw_write_slot(i_slot, sw_const(0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t i = sw_read_slot(i_slot);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i,
                            a.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t a_addr = sw_array_elem_addr(p, a.w[0], i, line);
    uint16_t b_addr = sw_array_elem_addr(p, b.w[0], i, line);
    uint16_t av = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), a_addr,
                          WIRE_NONE, WIRE_NONE, 0);
    uint16_t bv = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), b_addr,
                          WIRE_NONE, WIRE_NONE, 0);
    uint16_t eq = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, av, bv,
                          WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, eq, WIRE_NONE, WIRE_NONE, (int32_t)differ);
    sw_write_slot(i_slot, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1),
                                  WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)differ);
    sw_write_slot(res_slot, sw_const(0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    return sw_read_slot(res_slot);
}

static SwVal sw_string_has_affix(SwiftParser *p, SwVal s, SwVal affix,
                                 int suffix, int line) {
    if (s.n != 2 || affix.n != 2) cf_die(line, "swift: malformed String value");
    unsigned res_slot = sw_new_slot(p->core);
    sw_write_slot(res_slot, sw_const(0));
    uint32_t loop = cf_new_label(line);
    uint32_t next = cf_new_label(line);
    uint32_t hit = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    uint16_t too_long = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT,
                                affix.w[1], s.w[1], WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, too_long, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t start = suffix
        ? sw_node(OP_SUB, FLAG_PURE, 0, s.w[1], affix.w[1], WIRE_NONE, 0)
        : sw_const(0);
    unsigned i_slot = sw_new_slot(p->core);
    sw_write_slot(i_slot, sw_const(0));
    uint8_t aux = sw_mem_aux_i64();
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t i = sw_read_slot(i_slot);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i,
                            affix.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)hit);
    uint16_t s_idx = sw_node(OP_ADD, FLAG_PURE, 0, start, i, WIRE_NONE, 0);
    uint16_t s_addr = sw_array_elem_addr(p, s.w[0], s_idx, line);
    uint16_t cs = sw_node(OP_MEM_LD, FLAG_PURE, aux, s_addr, WIRE_NONE,
                          WIRE_NONE, 0);
    uint16_t f_addr = sw_array_elem_addr(p, affix.w[0], i, line);
    uint16_t cf = sw_node(OP_MEM_LD, FLAG_PURE, aux, f_addr, WIRE_NONE,
                          WIRE_NONE, 0);
    uint16_t eq = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, cs, cf,
                          WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, eq, WIRE_NONE, WIRE_NONE, (int32_t)next);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
    sw_write_slot(i_slot, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1),
                                  WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)hit);
    sw_write_slot(res_slot, sw_const(1));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_BOOL;
    out.n = 1;
    out.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                       sw_read_slot(res_slot), sw_const(0), WIRE_NONE, 0);
    return out;
}

/* S7e: bounded substring search. An empty needle is always contained. */
static SwVal sw_string_contains(SwiftParser *p, SwVal s, SwVal needle,
                                int line) {
    if (s.n != 2 || needle.n != 2) cf_die(line, "swift: malformed String value");
    unsigned res_slot = sw_new_slot(p->core);
    unsigned start_slot = sw_new_slot(p->core);
    unsigned j_slot = sw_new_slot(p->core);
    sw_write_slot(res_slot, sw_const(0));
    sw_write_slot(start_slot, sw_const(0));
    uint8_t aux = sw_mem_aux_i64();
    uint32_t loop = cf_new_label(line);
    uint32_t match_loop = cf_new_label(line);
    uint32_t match_next = cf_new_label(line);
    uint32_t next_start = cf_new_label(line);
    uint32_t found = cf_new_label(line);
    uint32_t done = cf_new_label(line);

    uint16_t fits = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE,
                            needle.w[1], s.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, fits, WIRE_NONE, WIRE_NONE, (int32_t)done);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t start = sw_read_slot(start_slot);
    uint16_t end = sw_node(OP_ADD, FLAG_PURE, 0, start, needle.w[1],
                           WIRE_NONE, 0);
    uint16_t in_bounds = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE,
                                 end, s.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, in_bounds, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_write_slot(j_slot, sw_const(0));

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match_loop);
    uint16_t j = sw_read_slot(j_slot);
    uint16_t j_more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                              j, needle.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, j_more, WIRE_NONE, WIRE_NONE, (int32_t)found);
    uint16_t sidx = sw_node(OP_ADD, FLAG_PURE, 0, start, j, WIRE_NONE, 0);
    uint16_t saddr = sw_array_elem_addr(p, s.w[0], sidx, line);
    uint16_t sc = sw_node(OP_MEM_LD, FLAG_PURE, aux, saddr, WIRE_NONE,
                          WIRE_NONE, 0);
    uint16_t naddr = sw_array_elem_addr(p, needle.w[0], j, line);
    uint16_t nc = sw_node(OP_MEM_LD, FLAG_PURE, aux, naddr, WIRE_NONE,
                          WIRE_NONE, 0);
    uint16_t eq = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, sc, nc,
                          WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, eq, WIRE_NONE, WIRE_NONE, (int32_t)match_next);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next_start);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match_next);
    sw_write_slot(j_slot, sw_node(OP_ADD, FLAG_PURE, 0, j, sw_const(1),
                                  WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match_loop);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next_start);
    sw_write_slot(start_slot, sw_node(OP_ADD, FLAG_PURE, 0, start,
                                      sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)found);
    sw_write_slot(res_slot, sw_const(1));

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_BOOL;
    out.n = 1;
    out.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                       sw_read_slot(res_slot), sw_const(0), WIRE_NONE, 0);
    return out;
}

/* S7e: ASCII case conversion (a-z / A-Z only). */
static SwVal sw_string_case(SwiftParser *p, SwVal s, int upper, int line) {
    if (s.n != 2) cf_die(line, "swift: malformed String value");
    uint32_t off = sw_string_alloc_site(p, SW_MAX_STRING,
                                        upper ? "String uppercased"
                                              : "String lowercased", line);
    uint16_t dst = sw_glob_addr(off);
    uint8_t aux = sw_mem_aux_i64();
    unsigned i_slot = sw_new_slot(p->core);
    sw_write_slot(i_slot, sw_const(0));
    uint32_t loop = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    uint16_t low = sw_const(upper ? 'a' : 'A');
    uint16_t high = sw_const(upper ? 'z' : 'Z');

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t i = sw_read_slot(i_slot);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, s.w[1],
                            WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t saddr = sw_array_elem_addr(p, s.w[0], i, line);
    uint16_t ch = sw_node(OP_MEM_LD, FLAG_PURE, aux, saddr, WIRE_NONE,
                          WIRE_NONE, 0);
    uint16_t ge = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, ch, low,
                          WIRE_NONE, 0);
    uint16_t le = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE, ch, high,
                          WIRE_NONE, 0);
    uint16_t in_range = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, ge, le,
                                WIRE_NONE, 0);
    uint16_t shifted = upper
        ? sw_node(OP_SUB, FLAG_PURE, 0, ch, sw_const(32), WIRE_NONE, 0)
        : sw_node(OP_ADD, FLAG_PURE, 0, ch, sw_const(32), WIRE_NONE, 0);
    uint16_t outch = sw_node(OP_MUX, FLAG_PURE, 0, shifted, ch, in_range, 0);
    uint16_t daddr = sw_array_elem_addr(p, dst, i, line);
    sw_node(OP_MEM_ST, 0, aux, daddr, WIRE_NONE, outch, 0);
    sw_write_slot(i_slot, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1),
                                  WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_STRING;
    out.n = 2;
    out.w[0] = dst;
    out.w[1] = s.w[1];
    return out;
}

/* S7e: replace non-overlapping occurrences of `from` with `to`, scanning
 * left to right and clamping the result to the 64-character storage. An empty
 * pattern leaves the source unchanged. */
static SwVal sw_string_replace(SwiftParser *p, SwVal s, SwVal from,
                               SwVal to, int line) {
    if (s.n != 2 || from.n != 2 || to.n != 2)
        cf_die(line, "swift: malformed String value");
    uint32_t off = sw_string_alloc_site(p, SW_MAX_STRING, "string replacement",
                                        line);
    uint16_t dst = sw_glob_addr(off);
    uint8_t aux = sw_mem_aux_i64();
    unsigned i_slot = sw_new_slot(p->core);
    unsigned j_slot = sw_new_slot(p->core);
    unsigned out_slot = sw_new_slot(p->core);
    sw_write_slot(i_slot, sw_const(0));
    sw_write_slot(out_slot, sw_const(0));
    uint32_t loop = cf_new_label(line);
    uint32_t copy_char = cf_new_label(line);
    uint32_t match_loop = cf_new_label(line);
    uint32_t match_next = cf_new_label(line);
    uint32_t append_match = cf_new_label(line);
    uint32_t app_loop = cf_new_label(line);
    uint32_t after_match = cf_new_label(line);
    uint32_t done = cf_new_label(line);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t i = sw_read_slot(i_slot);
    uint16_t more_src = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                                i, s.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more_src, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t out_len = sw_read_slot(out_slot);
    uint16_t has_room = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                                out_len, sw_const(SW_MAX_STRING), WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, has_room, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t from_nz = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT,
                               from.w[1], sw_const(0), WIRE_NONE, 0);
    uint16_t end = sw_node(OP_ADD, FLAG_PURE, 0, i, from.w[1], WIRE_NONE, 0);
    uint16_t in_bounds = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE,
                                 end, s.w[1], WIRE_NONE, 0);
    uint16_t possible = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, from_nz,
                                in_bounds, WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, possible, WIRE_NONE, WIRE_NONE, (int32_t)copy_char);
    sw_write_slot(j_slot, sw_const(0));

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match_loop);
    uint16_t j = sw_read_slot(j_slot);
    uint16_t j_more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                              j, from.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, j_more, WIRE_NONE, WIRE_NONE, (int32_t)append_match);
    uint16_t sidx = sw_node(OP_ADD, FLAG_PURE, 0, i, j, WIRE_NONE, 0);
    uint16_t saddr = sw_array_elem_addr(p, s.w[0], sidx, line);
    uint16_t sc = sw_node(OP_MEM_LD, FLAG_PURE, aux, saddr, WIRE_NONE,
                          WIRE_NONE, 0);
    uint16_t faddr = sw_array_elem_addr(p, from.w[0], j, line);
    uint16_t fc = sw_node(OP_MEM_LD, FLAG_PURE, aux, faddr, WIRE_NONE,
                          WIRE_NONE, 0);
    uint16_t eq = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, sc, fc,
                          WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, eq, WIRE_NONE, WIRE_NONE, (int32_t)match_next);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)copy_char);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match_next);
    sw_write_slot(j_slot, sw_node(OP_ADD, FLAG_PURE, 0, j, sw_const(1),
                                  WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match_loop);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)copy_char);
    uint16_t schar_addr = sw_array_elem_addr(p, s.w[0], i, line);
    uint16_t schar = sw_node(OP_MEM_LD, FLAG_PURE, aux, schar_addr,
                             WIRE_NONE, WIRE_NONE, 0);
    uint16_t caddr = sw_array_elem_addr(p, dst, out_len, line);
    sw_node(OP_MEM_ST, 0, aux, caddr, WIRE_NONE, schar, 0);
    sw_write_slot(out_slot, sw_node(OP_ADD, FLAG_PURE, 0, out_len,
                                    sw_const(1), WIRE_NONE, 0));
    sw_write_slot(i_slot, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1),
                                  WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)append_match);
    sw_write_slot(j_slot, sw_const(0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)app_loop);
    uint16_t aj = sw_read_slot(j_slot);
    uint16_t aj_more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                               aj, to.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, aj_more, WIRE_NONE, WIRE_NONE, (int32_t)after_match);
    uint16_t aout = sw_read_slot(out_slot);
    uint16_t aroom = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                             aout, sw_const(SW_MAX_STRING), WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, aroom, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t taddr = sw_array_elem_addr(p, to.w[0], aj, line);
    uint16_t tch = sw_node(OP_MEM_LD, FLAG_PURE, aux, taddr, WIRE_NONE,
                           WIRE_NONE, 0);
    uint16_t daddr = sw_array_elem_addr(p, dst, aout, line);
    sw_node(OP_MEM_ST, 0, aux, daddr, WIRE_NONE, tch, 0);
    sw_write_slot(out_slot, sw_node(OP_ADD, FLAG_PURE, 0, aout, sw_const(1),
                                    WIRE_NONE, 0));
    sw_write_slot(j_slot, sw_node(OP_ADD, FLAG_PURE, 0, aj, sw_const(1),
                                  WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)app_loop);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)after_match);
    sw_write_slot(i_slot, sw_node(OP_ADD, FLAG_PURE, 0, i, from.w[1],
                                  WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_STRING;
    out.n = 2;
    out.w[0] = dst;
    out.w[1] = sw_read_slot(out_slot);
    return out;
}

static int sw_parse_generic_type_args(SwiftParser *p, SwGenericType *gt,
                                      int line) {
    /* p->lex.t is '<'. */
    sw_next(&p->lex);
    int args[SW_MAX_GEN_PARAMS];
    int nargs = 0;
    for (;;) {
        if (nargs == SW_MAX_GEN_PARAMS)
            cf_die(line, "swift: too many type arguments");
        int t = sw_parse_type(p);
        if (sw_type_has_param(p, t))
            cf_die(line,
                   "swift: generic type argument containing a type parameter is not in the S8c subset");
        args[nargs++] = t;
        if (!sw_accept_sym(p, ",")) break;
    }
    sw_expect_sym(p, ">");
    if (nargs != gt->ntypes)
        cf_die(line, "swift: generic type '%s' expects %d type arguments, got %d",
               gt->name, gt->ntypes, nargs);
    return sw_instantiate_generic_type(p, gt, args, nargs, line);
}

static void sw_infer_bind(SwiftParser *p, int pat, int actual, int *bound,
                          int *types, int ntypes,
                          char tnames[SW_MAX_GEN_PARAMS][48],
                          const char *name, int line) {
    if (pat < 0) return;
    if (sw_is_param(p, pat)) {
        int k = p->types[pat].ref;
        if (k < 0 || k >= ntypes) return;
        if (actual < 0 || actual == SW_TYPE_VOID)
            cf_die(line, "swift: cannot infer generic type parameter '%s' for '%s'",
                   tnames[k], name);
        actual = sw_generic_infer_actual(p, actual);
        if (!bound[k]) {
            types[k] = actual;
            bound[k] = 1;
        } else if (types[k] != actual) {
            cf_die(line,
                   "swift: conflicting inferred types for generic parameter '%s' of '%s'",
                   tnames[k], name);
        }
        return;
    }
    if (p->types[pat].kind == SW_T_OPTIONAL) {
        int inner_pat = p->types[pat].inner;
        if (sw_is_param(p, inner_pat)) {
            if (actual < 0 || actual == SW_TYPE_VOID)
                cf_die(line, "swift: cannot infer generic type parameter for '%s'",
                       name);
            int actual_inner = sw_is_optional(p, actual)
                ? p->types[actual].inner : actual;
            actual_inner = sw_generic_infer_actual(p, actual_inner);
            sw_infer_bind(p, inner_pat, actual_inner, bound, types,
                          ntypes, tnames, name, line);
        }
    }
}

static SwVal sw_generic_struct_construct(SwiftParser *p, SwGenericType *gt,
                                         int explicit_tid, int line) {
    SwVal args[SW_MAX_FIELDS];
    int has[SW_MAX_FIELDS];
    memset(has, 0, sizeof(has));
    memset(args, 0, sizeof(args));
    int next_field = 0;
    int nargs = 0;
    sw_expect_sym(p, "(");
    if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
        for (;;) {
            if (nargs == SW_MAX_FIELDS)
                cf_die(line, "swift: too many arguments to '%s'", gt->name);
            int idx = -1;
            SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
            if (p->lex.t.kind == SW_ID) {
                SwToken lab = p->lex.t;
                sw_next(&p->lex);
                if (sw_accept_sym(p, ":")) {
                    for (int f = 0; f < gt->nfields; f++)
                        if (!strcmp(gt->fields[f].name, lab.text)) { idx = f; break; }
                    if (idx < 0)
                        cf_die(lab.line, "swift: struct '%s' has no field '%s'",
                               gt->name, lab.text);
                } else {
                    p->lex.pos = save.pos;
                    p->lex.line = save.line;
                    p->lex.t = save.t;
                }
            }
            if (idx < 0) idx = next_field;
            if (idx >= gt->nfields)
                cf_die(p->lex.t.line, "swift: too many arguments to '%s'", gt->name);
            next_field = idx + 1;
            args[idx] = sw_expr(p, 1);
            has[idx] = 1;
            nargs++;
            if (!sw_accept_sym(p, ",")) break;
        }
    }
    sw_expect_sym(p, ")");
    for (int f = 0; f < gt->nfields; f++)
        if (!has[f])
            cf_die(line, "swift: missing field '%s' in '%s' initializer",
                   gt->fields[f].name, gt->name);
    int tid = explicit_tid;
    if (tid < 0) {
        int types[SW_MAX_GEN_PARAMS];
        int bound[SW_MAX_GEN_PARAMS];
        for (int k = 0; k < SW_MAX_GEN_PARAMS; k++) { types[k] = 0; bound[k] = 0; }
        for (int f = 0; f < gt->nfields; f++)
            sw_infer_bind(p, gt->fields[f].ftype, args[f].type, bound, types,
                          gt->ntypes, gt->tnames, gt->name, line);
        for (int k = 0; k < gt->ntypes; k++)
            if (!bound[k])
                cf_die(line,
                       "swift: cannot infer generic type parameter '%s' for '%s'",
                       gt->tnames[k], gt->name);
        tid = sw_instantiate_generic_type(p, gt, types, gt->ntypes, line);
    }
    SwStruct *sd = &p->structs[p->types[tid].ref];
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = sd->type_id;
    out.n = sd->total_nvals;
    for (int f = 0; f < sd->nfields; f++) {
        SwVal cv = sw_convert(p, args[f], sd->fields[f].type, line);
        int fn = sw_type_nvals(p, sd->fields[f].type);
        if (cv.n != fn)
            cf_die(line, "swift: struct field has the wrong shape");
        cv = sw_copy_aggregate_field(p, cv, sd->fields[f].type, line);
        for (int j = 0; j < fn; j++)
            out.w[sd->field_off[f] + j] = cv.w[j];
    }
    return out;
}

static SwVal sw_generic_class_construct(SwiftParser *p, SwGenericType *gt,
                                        int explicit_tid, int line) {
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    int tid = explicit_tid;
    if (tid < 0) {
        if (!gt->has_init) {
            if (nargs != 0)
                cf_die(line, "swift: class '%s' has no init taking arguments", gt->name);
            cf_die(line, "swift: cannot infer generic type arguments for '%s'",
                   gt->name);
        }
        int types[SW_MAX_GEN_PARAMS];
        int bound[SW_MAX_GEN_PARAMS];
        for (int k = 0; k < SW_MAX_GEN_PARAMS; k++) { types[k] = 0; bound[k] = 0; }
        if (gt->init.is_generic) {
            SwGeneric *tg = &p->generics[gt->init.gen_index];
            if ((int)nargs != tg->nparams)
                cf_die(line, "swift: class '%s' init expects %d arguments, got %u",
                       gt->name, tg->nparams, nargs);
            for (unsigned i = 0; i < nargs; i++)
                sw_infer_bind(p, tg->ptypes[i], args[i].type, bound, types,
                              tg->ntypes, tg->tnames, "init", line);
            for (int k = 0; k < tg->ntypes; k++)
                if (!bound[k])
                    cf_die(line,
                           "swift: cannot infer generic type parameter '%s' for '%s'",
                           tg->tnames[k], gt->name);
            sw_check_generic_constraints(p, "init", tg->tnames, tg->ntypes,
                                         tg->nconstraints, tg->constraints,
                                         types, line);
            sw_check_generic_equalities(p, "init", tg->neq, tg->eq_lhs,
                                        tg->eq_rhs, types, tg->ntypes, line);
        } else {
            if ((int)nargs != gt->init.nparams)
                cf_die(line, "swift: class '%s' init expects %d arguments, got %u",
                       gt->name, gt->init.nparams, nargs);
            for (unsigned i = 0; i < nargs; i++)
                sw_infer_bind(p, gt->init.ptypes[i], args[i].type, bound, types,
                              gt->ntypes, gt->tnames, gt->name, line);
            for (int k = 0; k < gt->ntypes; k++)
                if (!bound[k])
                    cf_die(line,
                           "swift: cannot infer generic type parameter '%s' for '%s'",
                           gt->tnames[k], gt->name);
        }
        tid = sw_instantiate_generic_type(p, gt, types, gt->ntypes, line);
    }
    SwClass *cd = &p->classes[p->types[tid].ref];
    SwFunc *init = cd->has_init ? &cd->init : NULL;
    if (init && init->is_generic)
        init = sw_generic_instantiate(p, &p->generics[init->gen_index],
                                      args, nargs, line);
    if (init) {
        if ((int)nargs != init->nparams)
            cf_die(line, "swift: class '%s' init expects %d arguments, got %u",
                   gt->name, init->nparams, nargs);
    } else if (nargs != 0) {
        cf_die(line, "swift: class '%s' has no init taking arguments", gt->name);
    }
    uint16_t obj = sw_alloc_object(p, cd, line);
    if (init) {
        uint16_t flat[MAX_CALL_ARGS];
        unsigned nf = 0;
        flat[nf++] = obj;
        for (unsigned i = 0; i < nargs; i++) {
            SwVal a = sw_convert(p, args[i], init->ptypes[i], line);
            if (a.n != sw_type_nvals(p, init->ptypes[i]))
                cf_die(line, "swift: argument %u of class '%s' init has the wrong shape",
                       i, gt->name);
            for (int j = 0; j < a.n; j++) {
                if (nf == MAX_CALL_ARGS)
                    cf_die(line, "swift: too many flattened arguments");
                flat[nf++] = a.w[j];
            }
        }
        (void)sw_call_flat(p, init->core, flat, nf, 0, NULL, 0, line);
    }
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = cd->type_id;
    out.n = 1;
    out.w[0] = obj;
    return out;
}

static SwVal sw_primary(SwiftParser *p) {
    SwToken tok = p->lex.t;
    int line = tok.line;
    if (tok.kind == SW_STR)
        return sw_string_literal_expr(p, tok);
    if (tok.kind == SW_INT) {
        sw_next(&p->lex);
        SwVal v;
        memset(&v, 0, sizeof(v));
        v.type = 0;
        v.n = 1;
        v.w[0] = sw_const(tok.value);
        return v;
    }
    if (tok.kind == SW_SYM && !strcmp(tok.text, "["))
        return sw_array_literal(p);
    if (tok.kind == SW_SYM && strcmp(tok.text, "(") == 0) {
        sw_next(&p->lex);
        SwVal first = sw_expr(p, 1);
        if (sw_accept_sym(p, ",")) {
            SwVal parts[SW_MAX_FIELDS];
            int n = 0;
            parts[n++] = first;
            for (;;) {
                if (n == SW_MAX_FIELDS) cf_die(line, "swift: tuple has too many elements");
                if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")")) break;
                parts[n++] = sw_expr(p, 1);
                if (!sw_accept_sym(p, ",")) break;
            }
            sw_expect_sym(p, ")");
            int tps[SW_MAX_FIELDS];
            for (int i = 0; i < n; i++) {
                if (parts[i].type < 0)
                    cf_die(line, "swift: cannot infer a tuple element type from 'nil'");
                tps[i] = parts[i].type;
            }
            int tt = sw_tuple_type(p, tps, n, line);
            SwStruct *sd = &p->structs[p->types[tt].ref];
            SwVal out;
            memset(&out, 0, sizeof(out));
            out.type = tt;
            out.n = sd->total_nvals;
            for (int i = 0; i < n; i++) {
                SwVal cv = sw_convert(p, parts[i], sd->fields[i].type, line);
                int fn = sw_type_nvals(p, sd->fields[i].type);
                if (cv.n != fn) cf_die(line, "swift: tuple element has the wrong shape");
                cv = sw_copy_aggregate_field(p, cv, sd->fields[i].type, line);
                for (int j = 0; j < fn; j++)
                    out.w[sd->field_off[i] + j] = cv.w[j];
            }
            return out;
        }
        sw_expect_sym(p, ")");
        return first;
    }
    if (tok.kind == SW_SYM && strcmp(tok.text, ".") == 0) {
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID)
            cf_die(tok.line, "swift: expected an enum case or optional constructor after '.'");
        char name[48];
        snprintf(name, sizeof(name), "%s", p->lex.t.text);
        int ln = p->lex.t.line;
        sw_next(&p->lex);
        if (!strcmp(name, "none")) {
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))
                cf_die(ln, "swift: '.none' does not take an argument");
            SwVal v;
            memset(&v, 0, sizeof(v));
            v.type = SW_TYPE_DOT_NONE;
            v.n = 1;
            v.w[0] = sw_const(0);
            return v;
        }
        if (!strcmp(name, "some")) {
            sw_expect_sym(p, "(");
            SwVal inner = sw_expr(p, 1);
            sw_expect_sym(p, ")");
            if (inner.type == SW_TYPE_NIL || inner.type == SW_TYPE_DOT_NONE) {
                SwVal v;
                memset(&v, 0, sizeof(v));
                v.type = SW_TYPE_SOME;
                v.n = 1;
                v.w[0] = sw_const(0);
                v.some_depth = 1;
                v.some_base = inner.type;
                return v;
            }
            if (inner.type == SW_TYPE_SOME) {
                SwVal v = inner;
                v.some_depth++;
                return v;
            }
            if (inner.type < 0)
                cf_die(ln, "swift: invalid value in '.some(...)'");
            int inner_n = sw_type_nvals(p, inner.type);
            if (inner.n != inner_n)
                cf_die(ln, "swift: '.some(...)' payload has the wrong shape");
            int opt = sw_type_intern(p, SW_T_OPTIONAL, 0, inner.type);
            SwVal v;
            memset(&v, 0, sizeof(v));
            v.type = opt;
            v.n = 1 + inner_n;
            v.w[0] = sw_const(1);
            for (int i = 0; i < inner_n; i++) v.w[1 + i] = inner.w[i];
            return v;
        }
        int found = -1, found_ci = -1;
        for (int i = 0; i < p->enum_count; i++)
            for (int j = 0; j < p->enums[i].ncases; j++)
                if (!strcmp(p->enums[i].cases[j].name, name)) {
                    if (found >= 0) cf_die(ln, "swift: ambiguous enum case '.%s'", name);
                    found = i;
                    found_ci = j;
                }
        if (found < 0) cf_die(ln, "swift: unknown enum case '.%s'", name);
        return sw_enum_value(p, &p->enums[found], found_ci, ln);
    }
    if (tok.kind == SW_ID) {
        if (!strcmp(tok.text, "true") || !strcmp(tok.text, "false")) {
            sw_next(&p->lex);
            SwVal v;
            memset(&v, 0, sizeof(v));
            v.type = SW_TYPE_BOOL;
            v.n = 1;
            v.w[0] = sw_const(!strcmp(tok.text, "true") ? 1 : 0);
            return v;
        }
        if (!strcmp(tok.text, "nil")) {
            sw_next(&p->lex);
            SwVal v;
            memset(&v, 0, sizeof(v));
            v.type = -1;
            v.n = 1;
            v.w[0] = sw_const(0);
            return v;
        }
        sw_next(&p->lex);
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<") &&
            sw_generic(p, tok.text) && !sw_find_var(p, tok.text))
            cf_die(tok.line, "swift: explicit generic arguments are not in the S8a subset");
        /* S7d: String(Int) decimal conversion. */
        if (!strcmp(tok.text, "String") && p->lex.t.kind == SW_SYM &&
            !strcmp(p->lex.t.text, "(") && !sw_find_var(p, "String")) {
            int sline = p->lex.t.line;
            SwVal args[64];
            unsigned nargs = 0;
            sw_parse_call_args(p, args, &nargs, sline);
            if (nargs != 1)
                cf_die(sline, "swift: String(...) expects 1 argument, got %u", nargs);
            SwVal v = sw_convert(p, args[0], SW_TYPE_INT, sline);
            uint16_t w = sw_int_wire(p, v, "String(...)", sline);
            return sw_int_to_string(p, w, sline);
        }
        /* S8c: generic type construction and generic enum cases. */
        SwGenericType *gtype = sw_gen_type_find(p, tok.text);
        if (gtype && !sw_find_var(p, tok.text)) {
            int is_lt = p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<");
            int is_lp = p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(");
            int is_dot = p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".");
            if (is_lt || is_lp || is_dot) {
                int tid = -1;
                if (is_lt) tid = sw_parse_generic_type_args(p, gtype, tok.line);
                if (gtype->kind == 1) {
                    if (tid < 0 && !is_lp)
                        cf_die(tok.line, "swift: generic struct '%s' must be initialized",
                               gtype->name);
                    return sw_generic_struct_construct(p, gtype, tid, tok.line);
                }
                if (gtype->kind == 3) {
                    if (tid < 0 && !is_lp)
                        cf_die(tok.line, "swift: generic class '%s' must be initialized",
                               gtype->name);
                    return sw_generic_class_construct(p, gtype, tid, tok.line);
                }
                if (tid < 0)
                    cf_die(tok.line,
                           "swift: generic enum '%s' requires explicit type arguments in the S8c subset",
                           gtype->name);
                if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")))
                    cf_die(tok.line,
                           "swift: expected enum case after generic enum type '%s'",
                           gtype->name);
                sw_next(&p->lex);
                if (p->lex.t.kind != SW_ID)
                    cf_die(p->lex.t.line, "swift: expected an enum case after '.'");
                int ln = p->lex.t.line;
                SwEnum *genen = &p->enums[p->types[tid].ref];
                int ci = sw_enum_case_index(p, genen, p->lex.t.text, ln);
                sw_next(&p->lex);
                return sw_enum_value(p, genen, ci, ln);
            }
        }
        /* Enum member: Color.red */
        SwEnum *en = sw_enum_find(p, tok.text);
        if (en && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                cf_die(p->lex.t.line, "swift: expected an enum case after '.'");
            int ln = p->lex.t.line;
            int ci = sw_enum_case_index(p, en, p->lex.t.text, ln);
            sw_next(&p->lex);
            return sw_enum_value(p, en, ci, ln);
        }
        /* Actor initializer: Counter(1) */
        SwActor *ctor_actor = sw_actor_find(p, tok.text);
        if (ctor_actor && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))
            return sw_actor_construct(p, ctor_actor, tok.line);
        /* Class initializer: Counter(1) / Point(...) */
        SwClass *ctor_class = sw_class_find(p, tok.text);
        if (ctor_class && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))
            return sw_class_construct(p, ctor_class, tok.line);
        /* Struct initializer: Point(x: 1, y: 2) */
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(") &&
            sw_struct_find(p, tok.text)) {
            SwStruct *sd = sw_struct_find(p, tok.text);
            sw_next(&p->lex);
            SwVal init;
            memset(&init, 0, sizeof(init));
            init.type = sd->type_id;
            init.n = sd->total_nvals;
            int set[SW_MAX_FIELDS];
            memset(set, 0, sizeof(set));
            int next_field = 0;
            if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
                for (;;) {
                    int idx = -1;
                    SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
                    if (p->lex.t.kind == SW_ID) {
                        SwToken lab = p->lex.t;
                        sw_next(&p->lex);
                        if (sw_accept_sym(p, ":")) {
                            for (int f = 0; f < sd->nfields; f++)
                                if (!strcmp(sd->fields[f].name, lab.text)) { idx = f; break; }
                            if (idx < 0)
                                cf_die(lab.line, "swift: struct '%s' has no field '%s'",
                                       sd->name, lab.text);
                        } else {
                            p->lex.pos = save.pos;
                            p->lex.line = save.line;
                            p->lex.t = save.t;
                        }
                    }
                    if (idx < 0) idx = next_field;
                    if (idx >= sd->nfields)
                        cf_die(p->lex.t.line, "swift: too many arguments to '%s'", sd->name);
                    next_field = idx + 1;
                    SwVal arg = sw_expr(p, 1);
                    arg = sw_convert(p, arg, sd->fields[idx].type, line);
                    int fn = sw_type_nvals(p, sd->fields[idx].type);
                    if (arg.n != fn)
                        cf_die(line, "swift: struct field has the wrong shape");
                    arg = sw_copy_aggregate_field(p, arg, sd->fields[idx].type, line);
                    for (int j = 0; j < fn; j++)
                        init.w[sd->field_off[idx] + j] = arg.w[j];
                    set[idx] = 1;
                    if (!sw_accept_sym(p, ",")) break;
                }
            }
            sw_expect_sym(p, ")");
            for (int f = 0; f < sd->nfields; f++)
                if (!set[f])
                    cf_die(line, "swift: missing field '%s' in '%s' initializer",
                           sd->fields[f].name, sd->name);
            return init;
        }
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
            SwGeneric *g = sw_generic(p, tok.text);
            if (g) {
                SwVal args[64];
                unsigned nargs = 0;
                sw_parse_call_args(p, args, &nargs, tok.line);
                SwFunc *inst = sw_generic_instantiate(p, g, args, nargs, tok.line);
                return sw_call(p, inst, args, nargs, tok.line);
            }
            SwFunc *f = sw_func(p, tok.text);
            if (!f) cf_die(tok.line, "swift: unknown function '%s'", tok.text);
            SwVal args[64];
            unsigned nargs = 0;
            sw_parse_call_args(p, args, &nargs, tok.line);
            return sw_call(p, f, args, nargs, tok.line);
        }
        SwVar *plain = sw_var(p, tok.text, tok.line);
        if (plain->is_pending)
            cf_die(tok.line, "swift: async let value '%s' must be awaited with 'await'",
                   plain->name);
        return sw_read_var(p, plain);
    }
    cf_die(tok.line, "swift: expected an expression, found '%s'",
           tok.text[0] ? tok.text : "end of file");
    return (SwVal){0};
}

static SwVal sw_postfix(SwiftParser *p) {
    SwVal v = sw_primary(p);
    for (;;) {
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "[")) {
            int line = p->lex.t.line;
            if (!sw_is_array(p, v.type))
                cf_die(line, "swift: subscript requires an array value");
            if (v.n != 2) cf_die(line, "swift: malformed array value");
            int capacity = p->types[v.type].inner;
            sw_next(&p->lex);
            SwVal index = sw_expr(p, 1);
            sw_expect_sym(p, "]");
            if (sw_is_range(p, index.type)) {
                v = sw_array_slice(p, v, index, line);
                continue;
            }
            index = sw_convert(p, index, SW_TYPE_INT, line);
            uint16_t iw = sw_int_wire(p, index, "array subscript", line);
            sw_array_check_index(p, capacity, index, line);
            uint8_t aux = sw_mem_aux_i64();
            uint16_t addr = sw_array_elem_addr(p, v.w[0], iw, line);
            SwVal out;
            memset(&out, 0, sizeof(out));
            out.type = SW_TYPE_INT;
            out.n = 1;
            out.w[0] = sw_node(OP_MEM_LD, FLAG_PURE, aux, addr, WIRE_NONE,
                               WIRE_NONE, 0);
            v = out;
            continue;
        }
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "!")) {
            int line = p->lex.t.line;
            sw_next(&p->lex);
            if (!sw_is_optional(p, v.type))
                cf_die(line, "swift: postfix '!' requires an optional value");
            int inner = p->types[v.type].inner;
            int n = sw_type_nvals(p, inner);
            if (v.n != 1 + n)
                cf_die(line, "swift: optional value has the wrong shape");
            SwVal out;
            memset(&out, 0, sizeof(out));
            out.type = inner;
            out.n = n;
            for (int i = 0; i < n; i++) out.w[i] = v.w[1 + i];
            if (v.lv_var) {
                out.lv_var = v.lv_var;
                out.lv_off = v.lv_off + 1;
            }
            if (v.lv_mem) {
                out.lv_mem = 1;
                out.lv_base = v.lv_base;
                out.lv_byte_off = v.lv_byte_off + 8;
            }
            v = out;
            continue;
        }
        if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "."))) break;
        int line = p->lex.t.line;
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID && p->lex.t.kind != SW_INT)
            cf_die(line, "swift: expected a field name after '.'");
        char field[48];
        snprintf(field, sizeof(field), "%s", p->lex.t.text);
        sw_next(&p->lex);
        if (sw_is_string(p, v.type)) {
            int is_call = p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(");
            if (!strcmp(field, "count")) {
                if (is_call)
                    cf_die(line, "swift: String count is a property, not a method");
                SwVal out;
                memset(&out, 0, sizeof(out));
                out.type = SW_TYPE_INT;
                out.n = 1;
                out.w[0] = v.w[1];
                v = out;
                continue;
            }
            if (!strcmp(field, "isEmpty")) {
                if (is_call)
                    cf_die(line, "swift: String 'isEmpty' is a property, not a method");
                SwVal out;
                memset(&out, 0, sizeof(out));
                out.type = SW_TYPE_BOOL;
                out.n = 1;
                out.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                   v.w[1], sw_const(0), WIRE_NONE, 0);
                v = out;
                continue;
            }
            if (!strcmp(field, "hasPrefix") || !strcmp(field, "hasSuffix")) {
                if (!is_call)
                    cf_die(line, "swift: String method '%s' must be called", field);
                SwVal args[64];
                unsigned nargs = 0;
                sw_parse_call_args(p, args, &nargs, line);
                if (nargs != 1)
                    cf_die(line, "swift: '%s' expects 1 argument, got %u",
                           field, nargs);
                SwVal affix = sw_convert(p, args[0], SW_TYPE_STRING, line);
                v = sw_string_has_affix(p, v, affix,
                                        !strcmp(field, "hasSuffix"), line);
                continue;
            }
            if (!strcmp(field, "contains")) {
                if (!is_call)
                    cf_die(line, "swift: String method 'contains' must be called");
                SwVal args[64];
                unsigned nargs = 0;
                sw_parse_call_args(p, args, &nargs, line);
                if (nargs != 1)
                    cf_die(line, "swift: 'contains' expects 1 argument, got %u",
                           nargs);
                SwVal needle = sw_convert(p, args[0], SW_TYPE_STRING, line);
                v = sw_string_contains(p, v, needle, line);
                continue;
            }
            if (!strcmp(field, "uppercased") || !strcmp(field, "lowercased")) {
                if (!is_call)
                    cf_die(line, "swift: String method '%s' must be called", field);
                SwVal args[64];
                unsigned nargs = 0;
                sw_parse_call_args(p, args, &nargs, line);
                if (nargs != 0)
                    cf_die(line, "swift: '%s' expects no arguments, got %u",
                           field, nargs);
                v = sw_string_case(p, v, field[0] == 'u', line);
                continue;
            }
            if (!strcmp(field, "replacingOccurrences")) {
                if (!is_call)
                    cf_die(line,
                           "swift: String method 'replacingOccurrences' must be called");
                SwVal args[64];
                unsigned nargs = 0;
                sw_parse_call_args(p, args, &nargs, line);
                if (nargs != 2)
                    cf_die(line,
                           "swift: 'replacingOccurrences' expects 2 arguments, got %u",
                           nargs);
                SwVal from = sw_convert(p, args[0], SW_TYPE_STRING, line);
                SwVal to = sw_convert(p, args[1], SW_TYPE_STRING, line);
                v = sw_string_replace(p, v, from, to, line);
                continue;
            }
            if (is_call)
                cf_die(line, "swift: String method '%s' is not in the S7e subset",
                       field);
            cf_die(line, "swift: String has no member '%s'", field);
        }
        if (sw_is_array(p, v.type)) {
            int is_call = p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(");
            if (!strcmp(field, "count")) {
                if (is_call)
                    cf_die(line, "swift: array count is a property, not a method");
                SwVal out;
                memset(&out, 0, sizeof(out));
                out.type = SW_TYPE_INT;
                out.n = 1;
                out.w[0] = v.w[1];
                v = out;
                continue;
            }
            if (!strcmp(field, "isEmpty")) {
                if (is_call)
                    cf_die(line, "swift: array 'isEmpty' is a property, not a method");
                v = sw_array_is_empty(p, v, line);
                continue;
            }
            if (!strcmp(field, "first") || !strcmp(field, "last")) {
                if (is_call)
                    cf_die(line, "swift: array '%s' is a property, not a method",
                           field);
                v = sw_array_first_last(p, v, field[0] == 'l', line);
                continue;
            }
            if (is_call) {
                v = sw_array_method_call(p, v, field, line);
                continue;
            }
            if (!strcmp(field, "append") || !strcmp(field, "removeLast") ||
                !strcmp(field, "insert") || !strcmp(field, "remove") ||
                !strcmp(field, "removeAll") || !strcmp(field, "contains"))
                cf_die(line, "swift: array method '%s' must be called", field);
            cf_die(line, "swift: array has no member '%s'", field);
        }
        if (sw_is_actor(p, v.type)) {
            SwActor *ac = &p->actors[p->types[v.type].ref];
            int fi = sw_actor_field_index(ac, field);
            if (fi >= 0 && !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))) {
                if (!p->in_actor_method)
                    cf_die(line, "swift: actor '%s' field '%s' is isolated; call a method instead",
                           ac->name, field);
                if (v.n != ac->total_nvals)
                    cf_die(line, "swift: malformed actor self value");
                int fn = sw_type_nvals(p, ac->fields[fi].type);
                SwVal out;
                memset(&out, 0, sizeof(out));
                out.type = ac->fields[fi].type;
                out.n = fn;
                for (int j = 0; j < fn; j++)
                    out.w[j] = v.w[ac->field_off[fi] + j];
                v = out;
                continue;
            }
            int mi = sw_actor_method_index(ac, field);
            if (mi >= 0 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
                if (p->in_actor_method)
                    cf_die(line, "swift: calling an actor method on self is not in the S5b subset");
                v = sw_actor_call_method(p, ac, &ac->methods[mi], mi, v, line);
                continue;
            }
            if (fi >= 0)
                cf_die(line, "swift: actor field '%s.%s' is not callable", ac->name, field);
            if (mi >= 0)
                cf_die(line, "swift: actor method '%s.%s' must be called", ac->name, field);
            cf_die(line, "swift: actor '%s' has no method '%s'", ac->name, field);
        }
        if (sw_is_protocol(p, v.type)) {
            SwProtocol *pr = &p->protocols[p->types[v.type].ref];
            int pi = sw_protocol_prop_index(pr, field);
            if (pi >= 0 && !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))) {
                v = sw_proto_get_property(p, pr, &pr->props[pi], v, line);
                continue;
            }
            int mi = sw_protocol_method_index(pr, field);
            if (mi < 0) {
                if (pi >= 0)
                    cf_die(line, "swift: protocol property '%s.%s' is not callable",
                           pr->name, field);
                cf_die(line, "swift: protocol '%s' has no member '%s'", pr->name, field);
            }
            if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")))
                cf_die(line, "swift: protocol method '%s.%s' must be called", pr->name, field);
            SwVal args[64];
            unsigned nargs = 0;
            sw_parse_call_args(p, args, &nargs, line);
            v = sw_proto_call(p, pr, &pr->methods[mi], v, args, nargs, line);
            continue;
        }
        if (sw_is_class(p, v.type)) {
            SwClass *cd = &p->classes[p->types[v.type].ref];
            int fi = sw_class_field_index(cd, field);
            if (fi >= 0 && !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))) {
                if (v.n != 1) cf_die(line, "swift: malformed class value");
                uint16_t obj = v.w[0];
                v = sw_class_load_field(p, cd, fi, obj, line);
                v.lv_mem = 1;
                v.lv_base = obj;
                v.lv_byte_off = cd->field_off[fi] * 8;
                continue;
            }
            int mi = sw_class_method_index(cd, field);
            if (mi >= 0 && p->lex.t.kind == SW_SYM &&
                !strcmp(p->lex.t.text, "<") && cd->methods[mi].is_generic)
                cf_die(line, "swift: explicit generic arguments are not in the S8b subset");
            if (mi >= 0 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
                if (v.n != 1) cf_die(line, "swift: malformed class value");
                v = sw_class_call_method(p, cd, &cd->methods[mi], v.w[0], line);
                continue;
            }
            if (mi < 0 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
                SwFunc *dreq = NULL;
                SwProtocol *dpr = sw_proto_default_for_type(p, v.type, field, &dreq);
                if (dpr) {
                    v = sw_concrete_proto_call(p, dpr, dreq, v, line);
                    continue;
                }
            }
            if (fi >= 0)
                cf_die(line, "swift: class field '%s.%s' is not callable", cd->name, field);
            cf_die(line, "swift: class '%s' has no member '%s'", cd->name, field);
        }
        if (sw_is_enum(p, v.type)) {
            SwEnum *en = &p->enums[p->types[v.type].ref];
            int mi = sw_enum_method_index(en, field);
            if (mi >= 0 && p->lex.t.kind == SW_SYM &&
                !strcmp(p->lex.t.text, "<") && en->methods[mi].is_generic)
                cf_die(line, "swift: explicit generic arguments are not in the S8b subset");
            if (mi >= 0 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
                v = sw_value_call_method(p, v.type, en->name, &en->methods[mi], v, line);
                continue;
            }
            if (mi < 0 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
                SwFunc *dreq = NULL;
                SwProtocol *dpr = sw_proto_default_for_type(p, v.type, field, &dreq);
                if (dpr) {
                    v = sw_concrete_proto_call(p, dpr, dreq, v, line);
                    continue;
                }
            }
            if (mi >= 0)
                cf_die(line, "swift: method '%s.%s' must be called", en->name, field);
            cf_die(line, "swift: enum '%s' has no member '%s'", en->name, field);
        }
        if (!sw_is_struct(p, v.type))
            cf_die(line, "swift: member access on a non-struct value");
        SwStruct *sd = &p->structs[p->types[v.type].ref];
        int fi = -1;
        for (int i = 0; i < sd->nfields; i++)
            if (!strcmp(sd->fields[i].name, field)) { fi = i; break; }
        if (fi >= 0 && !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))) {
            int fn = sw_type_nvals(p, sd->fields[fi].type);
            SwVal out;
            memset(&out, 0, sizeof(out));
            out.type = sd->fields[fi].type;
            out.n = fn;
            for (int j = 0; j < fn; j++)
                out.w[j] = v.w[sd->field_off[fi] + j];
            if (v.lv_var) {
                out.lv_var = v.lv_var;
                out.lv_off = v.lv_off + sd->field_off[fi];
            }
            if (v.lv_mem) {
                out.lv_mem = 1;
                out.lv_base = v.lv_base;
                out.lv_byte_off = v.lv_byte_off + sd->field_off[fi] * 8;
            }
            v = out;
            continue;
        }
        int mi = sw_struct_method_index(sd, field);
        if (mi >= 0 && p->lex.t.kind == SW_SYM &&
            !strcmp(p->lex.t.text, "<") && sd->methods[mi].is_generic)
            cf_die(line, "swift: explicit generic arguments are not in the S8b subset");
        if (mi >= 0 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
            v = sw_value_call_method(p, v.type, sd->name, &sd->methods[mi], v, line);
            continue;
        }
        if (mi < 0 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
            SwFunc *dreq = NULL;
            SwProtocol *dpr = sw_proto_default_for_type(p, v.type, field, &dreq);
            if (dpr) {
                v = sw_concrete_proto_call(p, dpr, dreq, v, line);
                continue;
            }
        }
        if (fi >= 0)
            cf_die(line, "swift: struct field '%s.%s' is not callable", sd->name, field);
        if (mi >= 0)
            cf_die(line, "swift: method '%s.%s' must be called", sd->name, field);
        cf_die(line, "swift: struct '%s' has no member '%s'", sd->name, field);
    }
    return v;
}

static SwVal sw_unary(SwiftParser *p) {
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "await")) {
        int await_line = p->lex.t.line;
        sw_next(&p->lex);
        if (p->lex.t.kind == SW_ID) {
            SwVar *pv = sw_find_var(p, p->lex.t.text);
            if (pv && pv->is_pending) {
                sw_next(&p->lex);
                return sw_actor_await_pending(p, pv, await_line);
            }
        }
        return sw_unary(p);
    }
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "-")) {
        int line = p->lex.t.line;
        sw_next(&p->lex);
        SwVal value = sw_unary(p);
        uint16_t w = sw_int_wire(p, value, "unary '-'", line);
        uint16_t zero = sw_const(0);
        SwVal r;
        memset(&r, 0, sizeof(r));
        r.type = SW_TYPE_INT;
        r.n = 1;
        r.w[0] = sw_node(OP_SUB, FLAG_PURE, 0, zero, w, WIRE_NONE, 0);
        return r;
    }
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "!")) {
        int line = p->lex.t.line;
        sw_next(&p->lex);
        SwVal value = sw_unary(p);
        if (sw_is_optional(p, value.type)) {
            int inner = p->types[value.type].inner;
            int n = sw_type_nvals(p, inner);
            SwVal r;
            memset(&r, 0, sizeof(r));
            r.type = inner;
            r.n = n;
            for (int i = 0; i < n; i++) r.w[i] = value.w[1 + i];
            return r;
        }
        uint16_t w = sw_bool_wire(p, value, "unary '!'", line);
        uint16_t zero = sw_const(0);
        SwVal r;
        memset(&r, 0, sizeof(r));
        r.type = SW_TYPE_BOOL;
        r.n = 1;
        r.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, w, zero,
                         WIRE_NONE, 0);
        return r;
    }
    return sw_postfix(p);
}

/* S12: structural equality for nested optionals, with content comparison at
 * String/[Int] leaves. A value is equal when both tags are absent, or both
 * are present and the payloads compare equal recursively. */
static uint16_t sw_equal_value_wire(SwiftParser *p, int type, SwVal a, SwVal b,
                                    int line) {
    if (sw_is_optional(p, type)) {
        int inner = p->types[type].inner;
        int n = sw_type_nvals(p, inner);
        if (a.n != 1 + n || b.n != 1 + n)
            cf_die(line, "swift: malformed optional comparison");
        uint16_t a_some = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                  a.w[0], sw_const(0), WIRE_NONE, 0);
        uint16_t b_some = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                  b.w[0], sw_const(0), WIRE_NONE, 0);
        uint16_t both_none = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0,
            sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, a_some, WIRE_NONE, WIRE_NONE, 0),
            sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, b_some, WIRE_NONE, WIRE_NONE, 0),
            WIRE_NONE, 0);
        uint16_t both_some = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0,
                                     a_some, b_some, WIRE_NONE, 0);
        SwVal ap, bp;
        memset(&ap, 0, sizeof(ap));
        memset(&bp, 0, sizeof(bp));
        ap.type = bp.type = inner;
        ap.n = bp.n = n;
        for (int i = 0; i < n; i++) {
            ap.w[i] = a.w[1 + i];
            bp.w[i] = b.w[1 + i];
        }
        uint16_t inner_eq = sw_equal_value_wire(p, inner, ap, bp, line);
        return sw_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, both_none,
                       sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, both_some,
                               inner_eq, WIRE_NONE, 0), WIRE_NONE, 0);
    }
    if (sw_is_string(p, type))
        return sw_string_compare(p, a, b, "==", line).w[0];
    if (sw_is_array(p, type))
        return sw_array_equal_wire(p, a, b, line);
    int n = sw_type_nvals(p, type);
    if (a.n != n || b.n != n)
        cf_die(line, "swift: comparison value has the wrong shape");
    uint16_t eq = sw_const(1);
    for (int i = 0; i < n; i++) {
        uint16_t c = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                             a.w[i], b.w[i], WIRE_NONE, 0);
        eq = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, eq, c, WIRE_NONE, 0);
    }
    return eq;
}

static SwVal sw_binary(SwiftParser *p, SwVal left, const char *op, SwVal right,
                       int line) {
    int has_opt_operand = sw_is_optional(p, left.type) ||
                          sw_is_optional(p, right.type) ||
                          left.type == -1 || right.type == -1;
    if (!has_opt_operand &&
        (sw_is_string(p, left.type) || sw_is_string(p, right.type))) {
        if (!sw_is_string(p, left.type) || !sw_is_string(p, right.type))
            cf_die(line, "swift: string operators require two String values");
        if (left.n != 2 || right.n != 2)
            cf_die(line, "swift: malformed String value");
        if (!strcmp(op, "+"))
            return sw_string_concat(p, left, right, line);
        return sw_string_compare(p, left, right, op, line);
    }
    if (!strcmp(op, "..<") || !strcmp(op, "...")) {
        uint16_t lo = sw_int_wire(p, left, "range start", line);
        uint16_t hi = sw_int_wire(p, right, "range end", line);
        int type = sw_type_intern(p, SW_T_RANGE, 0,
                                  !strcmp(op, "...") ? 1 : 0);
        SwVal r;
        memset(&r, 0, sizeof(r));
        r.type = type;
        r.n = 2;
        r.w[0] = lo;
        r.w[1] = hi;
        return r;
    }
    if (!strcmp(op, "??")) {
        if (left.type < 0 || !sw_is_optional(p, left.type))
            cf_die(line, "swift: left side of nil-coalescing must be an optional");
        int inner = p->types[left.type].inner;
        if (sw_is_optional(p, right.type)) {
            if (p->types[right.type].inner != inner)
                cf_die(line, "swift: nil-coalescing optionals have different payload types");
            int n = sw_type_nvals(p, inner);
            if (left.n != 1 + n || right.n != 1 + n)
                cf_die(line, "swift: nil-coalescing operands have the wrong shape");
            SwVal r;
            memset(&r, 0, sizeof(r));
            r.type = left.type;
            r.n = 1 + n;
            r.w[0] = sw_node(OP_OR, FLAG_PURE, 0, left.w[0], right.w[0],
                             WIRE_NONE, 0);
            for (int i = 0; i < n; i++)
                r.w[1 + i] = sw_node(OP_MUX, FLAG_PURE, 0, left.w[1 + i],
                                     right.w[1 + i], left.w[0], 0);
            return r;
        }
        right = sw_convert(p, right, inner, line);
        int n = sw_type_nvals(p, inner);
        if (left.n != 1 + n || right.n != n)
            cf_die(line, "swift: nil-coalescing operands have the wrong shape");
        SwVal r;
        memset(&r, 0, sizeof(r));
        r.type = inner;
        r.n = n;
        for (int i = 0; i < n; i++)
            r.w[i] = sw_node(OP_MUX, FLAG_PURE, 0, left.w[1 + i], right.w[i],
                             left.w[0], 0);
        return r;
    }
    if (!strcmp(op, "===") || !strcmp(op, "!==")) {
        if (!sw_is_class(p, left.type) || !sw_is_class(p, right.type) ||
            p->types[left.type].ref != p->types[right.type].ref)
            cf_die(line, "swift: identity comparison requires two values of the same class type");
        if (left.n != 1 || right.n != 1)
            cf_die(line, "swift: malformed class value");
        uint8_t cc = !strcmp(op, "===") ? CC_EQ : CC_NE;
        SwVal r;
        memset(&r, 0, sizeof(r));
        r.type = SW_TYPE_BOOL;
        r.n = 1;
        r.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, left.w[0],
                         right.w[0], WIRE_NONE, 0);
        return r;
    }
    int is_eq = !strcmp(op, "==") || !strcmp(op, "!=");
    int has_opt = sw_is_optional(p, left.type) || sw_is_optional(p, right.type) ||
                  left.type == -1 || right.type == -1;
    if (has_opt) {
        if (!is_eq) cf_die(line, "swift: optional values only support == and != comparison");
        SwVal r;
        memset(&r, 0, sizeof(r));
        r.type = SW_TYPE_BOOL;
        r.n = 1;
        if (left.type == -1 && right.type == -1) {
            r.w[0] = sw_const(!strcmp(op, "==") ? 1 : 0);
            return r;
        }
        if ((left.type == -1 && sw_is_optional(p, right.type)) ||
            (right.type == -1 && sw_is_optional(p, left.type))) {
            SwVal opt = left.type == -1 ? right : left;
            if (opt.n < 1) cf_die(line, "swift: malformed optional");
            uint8_t cc = !strcmp(op, "==") ? CC_EQ : CC_NE;
            r.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, opt.w[0],
                             sw_const(0), WIRE_NONE, 0);
            return r;
        }
        if (left.type != -1 && right.type != -1 &&
            !sw_is_optional(p, left.type) && sw_is_optional(p, right.type))
            left = sw_convert(p, left, right.type, line);
        else if (left.type != -1 && right.type != -1 &&
                 sw_is_optional(p, left.type) && !sw_is_optional(p, right.type))
            right = sw_convert(p, right, left.type, line);
        if (sw_is_optional(p, left.type) && sw_is_optional(p, right.type)) {
            if (p->types[left.type].inner != p->types[right.type].inner)
                cf_die(line, "swift: comparing optionals of different types");
            int n = sw_type_nvals(p, left.type);
            if (left.n != n || right.n != n)
                cf_die(line, "swift: malformed optional comparison");
            uint16_t eq = sw_equal_value_wire(p, left.type, left, right, line);
            if (!strcmp(op, "==")) r.w[0] = eq;
            else r.w[0] = sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, eq,
                                  WIRE_NONE, WIRE_NONE, 0);
            return r;
        }
        cf_die(line, "swift: invalid comparison between optional and non-optional");
    }
    int is_arith = !strcmp(op, "+") || !strcmp(op, "-") || !strcmp(op, "*") ||
                   !strcmp(op, "/") || !strcmp(op, "%");
    int is_order = !strcmp(op, "<") || !strcmp(op, "<=") ||
                   !strcmp(op, ">") || !strcmp(op, ">=");
    uint16_t lw, rw;
    if (is_arith) {
        lw = sw_int_wire(p, left, op, line);
        rw = sw_int_wire(p, right, op, line);
    } else {
        if (is_eq && sw_is_bool(p, left.type) != sw_is_bool(p, right.type))
            cf_die(line, "swift: cannot compare a Bool with an Int");
        lw = sw_scalar(p, left, op, line);
        rw = sw_scalar(p, right, op, line);
        if (is_order && (sw_is_bool(p, left.type) || sw_is_bool(p, right.type)))
            cf_die(line, "swift: ordering comparison requires Int values");
    }
    SwVal r;
    memset(&r, 0, sizeof(r));
    r.type = is_arith ? SW_TYPE_INT : SW_TYPE_BOOL;
    r.n = 1;
    if (!strcmp(op, "+")) r.w[0] = sw_node(OP_ADD, FLAG_PURE, 0, lw, rw, WIRE_NONE, 0);
    else if (!strcmp(op, "-")) r.w[0] = sw_node(OP_SUB, FLAG_PURE, 0, lw, rw, WIRE_NONE, 0);
    else if (!strcmp(op, "*")) r.w[0] = sw_node(OP_MUL, FLAG_PURE, 0, lw, rw, WIRE_NONE, 0);
    else if (!strcmp(op, "/")) r.w[0] = sw_node(OP_SDIV, FLAG_PURE, 0, lw, rw, WIRE_NONE, 0);
    else if (!strcmp(op, "%")) r.w[0] = sw_node(OP_SMOD, FLAG_PURE, 0, lw, rw, WIRE_NONE, 0);
    else {
        uint8_t cc = CC_EQ;
        if (!strcmp(op, "<")) cc = CC_LT;
        else if (!strcmp(op, "<=")) cc = CC_LE;
        else if (!strcmp(op, ">")) cc = CC_GT;
        else if (!strcmp(op, ">=")) cc = CC_GE;
        else if (!strcmp(op, "==")) cc = CC_EQ;
        else if (!strcmp(op, "!=")) cc = CC_NE;
        else cf_die(line, "swift: unsupported operator '%s'", op);
        r.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, lw, rw, WIRE_NONE, 0);
    }
    return r;
}

static SwVal sw_short_circuit(SwiftParser *p, SwVal left, const char *op,
                              int prec, int line) {
    int is_and = !strcmp(op, "&&");
    uint16_t lw = sw_bool_wire(p, left, is_and ? "left operand of '&&'"
                                               : "left operand of '||'", line);
    uint16_t result_slot = sw_new_slot(p->core);
    sw_write_slot(result_slot, sw_const(is_and ? 0 : 1));
    uint32_t end = cf_new_label(line);
    sw_node(is_and ? OP_BRZ : OP_BRNZ, 0, 0, lw, WIRE_NONE, WIRE_NONE,
            (int32_t)end);
    SwVal right = sw_expr(p, prec + 1);
    uint16_t rw = sw_bool_wire(p, right, is_and ? "right operand of '&&'"
                                                : "right operand of '||'", line);
    uint16_t truth = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, rw,
                             sw_const(0), WIRE_NONE, 0);
    sw_write_slot(result_slot, truth);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_BOOL;
    out.n = 1;
    out.w[0] = sw_read_slot(result_slot);
    return out;
}

static SwVal sw_expr(SwiftParser *p, int minprec) {
    SwVal left = sw_unary(p);
    for (;;) {
        if (p->lex.t.kind != SW_SYM) break;
        int prec = sw_precedence(p->lex.t.text);
        if (prec < minprec) break;
        SwToken op = p->lex.t;
        sw_next(&p->lex);
        if (!strcmp(op.text, "&&") || !strcmp(op.text, "||")) {
            left = sw_short_circuit(p, left, op.text, prec, op.line);
            continue;
        }
        SwVal right = sw_expr(p, !strcmp(op.text, "??") ? prec : prec + 1);
        left = sw_binary(p, left, op.text, right, op.line);
    }
    return left;
}

/* --- statements ---------------------------------------------------------- */

static void sw_stmt(SwiftParser *p);

/* Struct returns use a transient global return buffer: the callee stores the
 * flattened fields and returns its address; the caller immediately loads them
 * into SSA wires, so a later call can reuse the buffer safely. */
static void sw_emit_return(SwiftParser *p, int has_value, SwVal value, int line) {
    if (p->in_mutating_method) {
        int self_n = p->mut_self_n;
        int ret_n = sw_type_nvals(p, p->cur_ret_type);
        if (self_n + ret_n > SW_RETBUF_WORDS)
            cf_die(line, "swift: mutating method result exceeds the return buffer");
        SwVal v;
        memset(&v, 0, sizeof(v));
        if (has_value) {
            v = sw_convert(p, value, p->cur_ret_type, line);
            if (v.n != ret_n)
                cf_die(line, "swift: mutating method return has the wrong shape");
        } else {
            v.type = p->cur_ret_type;
            v.n = ret_n;
            for (int i = 0; i < ret_n; i++) v.w[i] = sw_const(0);
        }
        sw_ensure_retbuf(p);
        uint8_t aux = (uint8_t)(MEM_AUX(MEM_I64, 0) | MEM_AUX_VOLATILE);
        for (int i = 0; i < self_n; i++) {
            uint16_t base = sw_retbuf_addr(p);
            sw_node(OP_MEM_ST, 0, aux, base, WIRE_NONE,
                    sw_read_slot((unsigned)i), i * 8);
        }
        for (int i = 0; i < ret_n; i++) {
            uint16_t base = sw_retbuf_addr(p);
            sw_node(OP_MEM_ST, 0, aux, base, WIRE_NONE,
                    v.w[i], (self_n + i) * 8);
        }
        uint16_t base = sw_retbuf_addr(p);
        sw_node(OP_RET, 0, 0, base, WIRE_NONE, WIRE_NONE, 0);
        return;
    }
    if (p->in_actor_method) {
        SwVal v;
        memset(&v, 0, sizeof(v));
        if (has_value) {
            v = sw_convert(p, value, p->cur_ret_type, line);
            if (v.n != 1) cf_die(line, "swift: actor method return must be scalar");
            sw_write_slot(p->actor_ret_slot, v.w[0]);
        } else {
            sw_write_slot(p->actor_ret_slot, sw_const(0));
        }
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)p->actor_ret_label);
        return;
    }
    int nret = sw_type_nvals(p, p->cur_ret_type);
    int nwb = p->ninout_count;
    if (nret > 1 || nwb > 0) {
        if (nret + nwb > SW_RETBUF_WORDS)
            cf_die(line, "swift: inout count write-back exceeds the return buffer");
        sw_ensure_retbuf(p);
        SwVal v;
        memset(&v, 0, sizeof(v));
        if (has_value) {
            v = sw_convert(p, value, p->cur_ret_type, line);
            if (v.n != nret) cf_die(line, "swift: return value has the wrong shape");
        } else {
            v.type = p->cur_ret_type;
            v.n = nret;
            for (int i = 0; i < nret; i++) v.w[i] = sw_const(0);
        }
        uint8_t aux = (uint8_t)(MEM_AUX(MEM_I64, 0) | MEM_AUX_VOLATILE);
        for (int i = 0; i < nret; i++) {
            uint16_t base = sw_retbuf_addr(p);
            sw_node(OP_MEM_ST, 0, aux, base, WIRE_NONE, v.w[i], (int32_t)(i * 8));
        }
        /* S6f: the live count of each inout [Int] parameter follows the
         * nominal return words so the caller can write it back. */
        for (int k = 0; k < nwb; k++) {
            uint16_t base = sw_retbuf_addr(p);
            sw_node(OP_MEM_ST, 0, aux, base, WIRE_NONE,
                    sw_read_slot(p->inout_count_slots[k]),
                    (int32_t)((nret + k) * 8));
        }
        uint16_t base = sw_retbuf_addr(p);
        sw_node(OP_RET, 0, 0, base, WIRE_NONE, WIRE_NONE, 0);
        return;
    }
    SwVal v;
    memset(&v, 0, sizeof(v));
    if (has_value) {
        v = sw_convert(p, value, p->cur_ret_type, line);
        if (v.n != 1) cf_die(line, "swift: scalar return has the wrong shape");
    } else {
        v.type = p->cur_ret_type;
        v.n = 1;
        v.w[0] = sw_const(0);
    }
    sw_node(OP_RET, 0, 0, v.w[0], WIRE_NONE, WIRE_NONE, 0);
}

static void sw_block(SwiftParser *p) {
    sw_expect_sym(p, "{");
    unsigned saved = p->var_count;
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        if (p->lex.t.kind == SW_EOF)
            cf_die(p->lex.t.line, "swift: unterminated block");
        sw_stmt(p);
    }
    sw_expect_sym(p, "}");
    p->var_count = saved;
}

static void sw_array_copy_dynamic(SwiftParser *p, uint16_t dest, uint16_t src,
                                    uint16_t count, int line) {
    unsigned idx_slot = sw_new_slot(p->core);
    sw_write_slot(idx_slot, sw_const(0));
    uint32_t loop = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t idx = sw_read_slot(idx_slot);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                            idx, count, WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t src_addr = sw_array_elem_addr(p, src, idx, line);
    uint16_t word = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), src_addr,
                            WIRE_NONE, WIRE_NONE, 0);
    uint16_t dst_addr = sw_array_elem_addr(p, dest, idx, line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dst_addr, WIRE_NONE, word, 0);
    uint16_t next = sw_node(OP_ADD, FLAG_PURE, 0, idx, sw_const(1),
                            WIRE_NONE, 0);
    sw_write_slot(idx_slot, next);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
}

static int sw_array_const_count(uint16_t count, long long *out) {
    return sw_const_eval(count, out, 0);
}

static void sw_array_copy_count(SwiftParser *p, uint16_t dest, uint16_t src,
                                uint16_t count, int capacity, int line) {
    long long known;
    if (sw_array_const_count(count, &known)) {
        if (known < 0 || known > capacity)
            cf_die(line, "swift: array value exceeds the %d-element capacity",
                   capacity);
        sw_array_copy(p, dest, src, (int)known, line);
    } else {
        sw_array_copy_dynamic(p, dest, src, count, line);
    }
}

static void sw_array_store(SwiftParser *p, SwVar *v, SwVal value, int line) {
    uint16_t dest = sw_read_slot(v->slots[0]);
    sw_write_slot(v->slots[1], value.w[1]);
    sw_array_copy_count(p, dest, value.w[0], value.w[1], SW_MAX_ARRAY, line);
}

static void sw_add_local(SwiftParser *p, const char *name, int type, SwVal value,
                         int line) {
    if (p->var_count == SW_MAX_VARS) cf_die(line, "swift: too many variables");
    int n = sw_type_nvals(p, type);
    if (n > SW_MAX_WIRES) cf_die(line, "swift: value exceeds the flattened wire limit");
    SwVar *v = &p->vars[p->var_count];
    memset(v, 0, sizeof(*v));
    snprintf(v->name, sizeof(v->name), "%s", name);
    v->type = type;
    v->n = n;
    for (int i = 0; i < n; i++) v->slots[i] = sw_new_slot(p->core);
    p->var_count++;
    if (value.type == -2) return;
    if (sw_is_array(p, type)) {
        uint32_t off = sw_array_alloc_site(p, SW_MAX_ARRAY, "array local", line);
        value = sw_convert(p, value, type, line);
        sw_write_slot(v->slots[0], sw_glob_addr(off));
        sw_write_slot(v->slots[1], value.w[1]);
        sw_array_copy_count(p, sw_read_slot(v->slots[0]), value.w[0],
                            value.w[1], SW_MAX_ARRAY, line);
        return;
    }
    if (sw_is_string(p, type)) {
        uint32_t off = sw_string_alloc_site(p, SW_MAX_STRING, "string local", line);
        value = sw_convert(p, value, type, line);
        if (value.n != 2) cf_die(line, "swift: malformed String value");
        sw_write_slot(v->slots[0], sw_glob_addr(off));
        sw_string_store(p, v, value, line);
        return;
    }
    int opt_leaf = sw_optional_aggregate_leaf(p, type);
    if (opt_leaf >= 0) {
        int tags = n - 2;
        uint32_t off = sw_is_string(p, opt_leaf)
            ? sw_string_alloc_site(p, SW_MAX_STRING, "optional string local", line)
            : sw_array_alloc_site(p, SW_MAX_ARRAY, "optional array local", line);
        value = sw_convert(p, value, type, line);
        if (value.n != n)
            cf_die(line, "swift: malformed optional aggregate value");
        uint16_t count = sw_optional_safe_count_wires(p, type, value, line);
        uint16_t dst = sw_glob_addr(off);
        sw_array_copy_dynamic(p, dst, value.w[n - 2], count, line);
        for (int i = 0; i < tags; i++)
            sw_write_slot(v->slots[i], value.w[i]);
        sw_write_slot(v->slots[tags], dst);
        sw_write_slot(v->slots[tags + 1], count);
        return;
    }
    sw_write_var(p, v, value);
}

static int sw_parse_pattern(SwiftParser *p, SwPat *pat) {
    int line = p->lex.t.line;
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
        sw_next(&p->lex);
        if (pat->count >= 32) cf_die(line, "swift: pattern too large");
        int self = pat->count++;
        pat->nodes[self].kind = 1;
        pat->nodes[self].line = line;
        pat->nodes[self].child_count = 0;
        while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
            if (pat->nodes[self].child_count == SW_MAX_FIELDS)
                cf_die(line, "swift: tuple pattern has too many elements");
            int ch = sw_parse_pattern(p, pat);
            pat->nodes[self].child[pat->nodes[self].child_count++] = ch;
            if (!sw_accept_sym(p, ",")) break;
        }
        sw_expect_sym(p, ")");
        return self;
    }
    if (p->lex.t.kind != SW_ID)
        cf_die(line, "swift: expected a binding name or tuple pattern");
    if (pat->count >= 32) cf_die(line, "swift: pattern too large");
    int self = pat->count++;
    memset(&pat->nodes[self], 0, sizeof(pat->nodes[self]));
    pat->nodes[self].line = line;
    snprintf(pat->nodes[self].name, sizeof(pat->nodes[self].name), "%s", p->lex.t.text);
    pat->nodes[self].kind = !strcmp(p->lex.t.text, "_") ? 2 : 0;
    sw_next(&p->lex);
    return self;
}

static void sw_bind_pattern(SwiftParser *p, const SwPat *pat, int node,
                            SwVal value, int type, int line) {
    const SwPatNode *n = &pat->nodes[node];
    if (n->kind == 2) return;
    if (n->kind == 0) {
        sw_add_local(p, n->name, type, value, line);
        return;
    }
    if (!sw_is_struct(p, type))
        cf_die(n->line, "swift: tuple pattern requires a tuple value");
    SwStruct *sd = &p->structs[p->types[type].ref];
    if (!sd->is_tuple || n->child_count != sd->nfields)
        cf_die(n->line, "swift: tuple pattern does not match the value shape");
    for (int i = 0; i < n->child_count; i++) {
        int ft = sd->fields[i].type;
        int fn = sw_type_nvals(p, ft);
        SwVal fv;
        memset(&fv, 0, sizeof(fv));
        fv.type = ft;
        fv.n = fn;
        for (int j = 0; j < fn; j++)
            fv.w[j] = value.w[sd->field_off[i] + j];
        sw_bind_pattern(p, pat, n->child[i], fv, ft, n->line);
    }
}

static int sw_pattern_assign_ahead(const SwLexer *lex) {
    SwLexer tmp = *lex;
    if (!(tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, "("))) return 0;
    int depth = 0;
    for (;;) {
        if (tmp.t.kind == SW_EOF) return 0;
        if (tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, "(")) {
            depth++;
        } else if (tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, ")")) {
            depth--;
            if (depth == 0) {
                sw_next(&tmp);
                return tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, "=");
            }
            if (depth < 0) return 0;
        } else if (tmp.t.kind != SW_ID &&
                   !(tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, ","))) {
            return 0;
        }
        sw_next(&tmp);
    }
}

static void sw_assign_pattern(SwiftParser *p, const SwPat *pat, int node,
                              SwVal value, int type, int line) {
    const SwPatNode *n = &pat->nodes[node];
    if (n->kind == 2) return;
    if (n->kind == 0) {
        SwVar *v = sw_var(p, n->name, n->line);
        if (v->is_pending)
            cf_die(n->line, "swift: cannot assign to async let value '%s'", v->name);
        SwVal cv = sw_convert(p, value, v->type, n->line);
        if (sw_is_array(p, v->type)) {
            sw_array_store(p, v, cv, n->line);
            (void)line;
            return;
        }
        if (sw_optional_aggregate_leaf(p, v->type) >= 0) {
            sw_store_optional_aggregate(p, v, cv, n->line);
            (void)line;
            return;
        }
        if (cv.n != v->n)
            cf_die(n->line, "swift: assignment pattern value has the wrong shape");
        for (int i = 0; i < v->n; i++) sw_write_slot(v->slots[i], cv.w[i]);
        (void)line;
        return;
    }
    if (!sw_is_struct(p, type))
        cf_die(n->line, "swift: tuple assignment pattern requires a tuple value");
    SwStruct *sd = &p->structs[p->types[type].ref];
    if (!sd->is_tuple || n->child_count != sd->nfields)
        cf_die(n->line, "swift: tuple pattern does not match the value shape");
    for (int i = 0; i < n->child_count; i++) {
        int ft = sd->fields[i].type;
        int fn = sw_type_nvals(p, ft);
        SwVal fv;
        memset(&fv, 0, sizeof(fv));
        fv.type = ft;
        fv.n = fn;
        for (int j = 0; j < fn; j++)
            fv.w[j] = value.w[sd->field_off[i] + j];
        sw_assign_pattern(p, pat, n->child[i], fv, ft, n->line);
    }
}

static void sw_condition_clauses(SwiftParser *p, uint32_t fail_label) {
    for (;;) {
        int line = p->lex.t.line;
        if (p->lex.t.kind == SW_ID &&
            (!strcmp(p->lex.t.text, "let") || !strcmp(p->lex.t.text, "var"))) {
            sw_next(&p->lex);
            SwPat pat;
            memset(&pat, 0, sizeof(pat));
            int root = sw_parse_pattern(p, &pat);
            int annotated = -1;
            if (sw_accept_sym(p, ":")) annotated = sw_parse_type(p);
            sw_expect_sym(p, "=");
            SwVal val = sw_expr(p, 1);
            SwVal optval;
            int inner = -1;
            if (annotated >= 0 && sw_is_optional(p, annotated)) {
                optval = sw_convert(p, val, annotated, line);
                inner = p->types[annotated].inner;
            } else if (val.type >= 0 && sw_is_optional(p, val.type)) {
                optval = val;
                inner = p->types[val.type].inner;
                if (annotated >= 0 && annotated != inner)
                    cf_die(line, "swift: optional binding type annotation does not match the optional payload");
            } else {
                cf_die(line, "swift: optional binding requires an optional value");
            }
            int inner_n = sw_type_nvals(p, inner);
            if (optval.n != 1 + inner_n)
                cf_die(line, "swift: optional value has the wrong shape");
            sw_node(OP_BRZ, 0, 0, optval.w[0], WIRE_NONE, WIRE_NONE,
                    (int32_t)fail_label);
            SwVal bound;
            memset(&bound, 0, sizeof(bound));
            bound.type = inner;
            bound.n = inner_n;
            for (int i = 0; i < inner_n; i++) bound.w[i] = optval.w[1 + i];
            sw_bind_pattern(p, &pat, root, bound, inner, line);
        } else {
            SwVal cond = sw_expr(p, 1);
            uint16_t cw = sw_cond(p, cond, line);
            sw_node(OP_BRZ, 0, 0, cw, WIRE_NONE, WIRE_NONE, (int32_t)fail_label);
        }
        if (!sw_accept_sym(p, ",")) break;
    }
}

static void sw_if(SwiftParser *p) {
    int line = p->lex.t.line;
    uint32_t else_label = cf_new_label(line);
    uint32_t end_label = cf_new_label(line);
    unsigned saved = p->var_count;
    sw_condition_clauses(p, else_label);
    sw_block(p);
    p->var_count = saved;
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "else")) {
        sw_next(&p->lex);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end_label);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)else_label);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "if")) {
            sw_next(&p->lex);
            sw_if(p);
        } else {
            sw_block(p);
        }
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end_label);
    } else {
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)else_label);
    }
}

typedef enum {
    SW_SK_WILD,
    SW_SK_BIND,
    SW_SK_INT,
    SW_SK_ENUM,
    SW_SK_NIL,
    SW_SK_SOME,
    SW_SK_TUPLE
} SwSKind;

#define SW_SWPAT_MAX 64
#define SW_MAX_BINDS 64

typedef struct {
    SwSKind kind;
    int line;
    int case_idx;
    long long value;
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
} SwBinding;

typedef struct {
    SwBinding items[SW_MAX_BINDS];
    int count;
} SwBindings;

static int sw_spat_add(SwSPat *sp, SwSKind kind, int line) {
    if (sp->count >= SW_SWPAT_MAX)
        cf_die(line, "swift: switch pattern too large");
    int id = sp->count++;
    memset(&sp->nodes[id], 0, sizeof(sp->nodes[id]));
    sp->nodes[id].kind = kind;
    sp->nodes[id].line = line;
    return id;
}

static int sw_switch_pattern(SwiftParser *p, SwSPat *sp, int type, int bind_mode) {
    int line = p->lex.t.line;
    if (p->lex.t.kind == SW_ID &&
        (!strcmp(p->lex.t.text, "let") || !strcmp(p->lex.t.text, "var"))) {
        sw_next(&p->lex);
        bind_mode = 1;
    }
    if (sw_is_optional(p, type)) {
        int inner = p->types[type].inner;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "nil")) {
            sw_next(&p->lex);
            return sw_spat_add(sp, SW_SK_NIL, line);
        }
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                cf_die(p->lex.t.line, "swift: expected .none or .some in optional pattern");
            char name[48];
            int ln = p->lex.t.line;
            snprintf(name, sizeof(name), "%s", p->lex.t.text);
            sw_next(&p->lex);
            if (!strcmp(name, "none"))
                return sw_spat_add(sp, SW_SK_NIL, ln);
            if (!strcmp(name, "some")) {
                sw_expect_sym(p, "(");
                int child = sw_switch_pattern(p, sp, inner, bind_mode);
                sw_expect_sym(p, ")");
                int id = sw_spat_add(sp, SW_SK_SOME, ln);
                sp->nodes[id].child[0] = child;
                sp->nodes[id].child_count = 1;
                return id;
            }
            cf_die(ln, "swift: optional switch only supports .none and .some patterns");
        }
        if (p->lex.t.kind == SW_ID) {
            char name[48];
            int ln = p->lex.t.line;
            snprintf(name, sizeof(name), "%s", p->lex.t.text);
            sw_next(&p->lex);
            if (!sw_accept_sym(p, "?")) {
                if (!bind_mode)
                    cf_die(ln, "swift: optional binding pattern '%s' must be followed by '?'", name);
                int id = sw_spat_add(sp, SW_SK_BIND, ln);
                snprintf(sp->nodes[id].name, sizeof(sp->nodes[id].name), "%s", name);
                return id;
            }
            int child;
            if (!strcmp(name, "_"))
                child = sw_spat_add(sp, SW_SK_WILD, ln);
            else {
                child = sw_spat_add(sp, SW_SK_BIND, ln);
                snprintf(sp->nodes[child].name, sizeof(sp->nodes[child].name), "%s", name);
            }
            int id = sw_spat_add(sp, SW_SK_SOME, ln);
            sp->nodes[id].child[0] = child;
            sp->nodes[id].child_count = 1;
            return id;
        }
        int neg = 0;
        if (sw_accept_sym(p, "-")) neg = 1;
        if (p->lex.t.kind == SW_INT) {
            int ln = p->lex.t.line;
            long long value = p->lex.t.value;
            sw_next(&p->lex);
            if (!sw_accept_sym(p, "?"))
                cf_die(ln, "swift: optional literal pattern must end with '?'");
            int child = sw_spat_add(sp, SW_SK_INT, ln);
            sp->nodes[child].value = neg ? -value : value;
            int id = sw_spat_add(sp, SW_SK_SOME, ln);
            sp->nodes[id].child[0] = child;
            sp->nodes[id].child_count = 1;
            return id;
        }
        cf_die(p->lex.t.line, "swift: expected nil, .none, .some(...), let x? or an integer? pattern");
    }
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
        if (!sw_is_enum(p, type))
            cf_die(line, "swift: enum case pattern requires an enum value");
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID)
            cf_die(p->lex.t.line, "swift: expected an enum case after '.'");
        char name[48];
        int ln = p->lex.t.line;
        snprintf(name, sizeof(name), "%s", p->lex.t.text);
        sw_next(&p->lex);
        SwEnum *en = &p->enums[p->types[type].ref];
        int ci = sw_enum_case_index(p, en, name, ln);
        SwEnumCase *ec = &en->cases[ci];
        int id = sw_spat_add(sp, SW_SK_ENUM, ln);
        sp->nodes[id].case_idx = ci;
        sp->nodes[id].value = ec->value;
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
            if (ec->nfields == 0)
                cf_die(ln, "swift: enum case '%s' has no associated values", ec->name);
            sw_next(&p->lex);
            int fi = 0;
            if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
                for (;;) {
                    if (fi >= ec->nfields)
                        cf_die(p->lex.t.line, "swift: too many associated values for '%s'", ec->name);
                    sp->nodes[id].child[fi] =
                        sw_switch_pattern(p, sp, ec->field_types[fi], bind_mode);
                    fi++;
                    if (!sw_accept_sym(p, ",")) break;
                }
            }
            sw_expect_sym(p, ")");
            if (fi != ec->nfields)
                cf_die(ln, "swift: case '%s' expects %d associated value(s)", ec->name, ec->nfields);
            sp->nodes[id].child_count = fi;
        } else if (ec->nfields > 0) {
            cf_die(ln, "swift: case '%s' needs associated value bindings", ec->name);
        }
        return id;
    }
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
        if (!sw_is_struct(p, type))
            cf_die(line, "swift: tuple pattern requires a tuple value");
        SwStruct *sd = &p->structs[p->types[type].ref];
        if (!sd->is_tuple)
            cf_die(line, "swift: tuple pattern requires a tuple value");
        sw_next(&p->lex);
        int id = sw_spat_add(sp, SW_SK_TUPLE, line);
        int fi = 0;
        if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
            for (;;) {
                if (fi >= sd->nfields)
                    cf_die(p->lex.t.line, "swift: too many tuple pattern elements");
                sp->nodes[id].child[fi] =
                    sw_switch_pattern(p, sp, sd->fields[fi].type, bind_mode);
                fi++;
                if (!sw_accept_sym(p, ",")) break;
            }
        }
        sw_expect_sym(p, ")");
        if (fi != sd->nfields)
            cf_die(line, "swift: tuple pattern does not match the value shape");
        sp->nodes[id].child_count = fi;
        return id;
    }
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "_")) {
        sw_next(&p->lex);
        return sw_spat_add(sp, SW_SK_WILD, line);
    }
    if (p->lex.t.kind == SW_ID && bind_mode) {
        int id = sw_spat_add(sp, SW_SK_BIND, line);
        snprintf(sp->nodes[id].name, sizeof(sp->nodes[id].name), "%s", p->lex.t.text);
        sw_next(&p->lex);
        return id;
    }
    if (type == 0) {
        int neg = 0;
        if (sw_accept_sym(p, "-")) neg = 1;
        if (p->lex.t.kind != SW_INT)
            cf_die(p->lex.t.line, "swift: expected an integer pattern in case");
        long long value = p->lex.t.value;
        int ln = p->lex.t.line;
        sw_next(&p->lex);
        int id = sw_spat_add(sp, SW_SK_INT, ln);
        sp->nodes[id].value = neg ? -value : value;
        return id;
    }
    cf_die(p->lex.t.line, "swift: expected a pattern in case");
    return 0;
}

static uint16_t sw_match_pattern(SwiftParser *p, const SwSPat *sp, int idx,
                                 int type, SwVal value, SwBindings *binds) {
    const SwSPatNode *n = &sp->nodes[idx];
    switch (n->kind) {
    case SW_SK_WILD:
        return sw_const(1);
    case SW_SK_BIND: {
        if (binds->count >= SW_MAX_BINDS)
            cf_die(n->line, "swift: too many bindings in a switch case");
        SwBinding *b = &binds->items[binds->count++];
        snprintf(b->name, sizeof(b->name), "%s", n->name);
        b->type = type;
        b->val = value;
        return sw_const(1);
    }
    case SW_SK_INT:
        if (type != 0)
            cf_die(n->line, "swift: integer pattern requires an Int value");
        if (value.n != 1)
            cf_die(n->line, "swift: malformed integer pattern value");
        return sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, value.w[0],
                       sw_const(n->value), WIRE_NONE, 0);
    case SW_SK_NIL:
    case SW_SK_SOME: {
        if (!sw_is_optional(p, type))
            cf_die(n->line, "swift: optional pattern requires an optional value");
        int inner = p->types[type].inner;
        int inner_n = sw_type_nvals(p, inner);
        if (value.n != 1 + inner_n)
            cf_die(n->line, "swift: malformed optional value in switch");
        if (n->kind == SW_SK_NIL)
            return sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, value.w[0],
                           sw_const(0), WIRE_NONE, 0);
        uint16_t tag = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, value.w[0],
                               sw_const(1), WIRE_NONE, 0);
        SwVal iv;
        memset(&iv, 0, sizeof(iv));
        iv.type = inner;
        iv.n = inner_n;
        for (int i = 0; i < inner_n; i++) iv.w[i] = value.w[1 + i];
        uint16_t sub = sw_match_pattern(p, sp, n->child[0], inner, iv, binds);
        return sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, tag, sub, WIRE_NONE, 0);
    }
    case SW_SK_TUPLE: {
        if (!sw_is_struct(p, type))
            cf_die(n->line, "swift: tuple pattern requires a tuple value");
        SwStruct *sd = &p->structs[p->types[type].ref];
        if (!sd->is_tuple || n->child_count != sd->nfields)
            cf_die(n->line, "swift: tuple pattern does not match the value shape");
        uint16_t cond = sw_const(1);
        for (int i = 0; i < sd->nfields; i++) {
            int ft = sd->fields[i].type;
            int fn = sw_type_nvals(p, ft);
            SwVal fv;
            memset(&fv, 0, sizeof(fv));
            fv.type = ft;
            fv.n = fn;
            for (int j = 0; j < fn; j++)
                fv.w[j] = value.w[sd->field_off[i] + j];
            uint16_t sub = sw_match_pattern(p, sp, n->child[i], ft, fv, binds);
            cond = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, cond, sub, WIRE_NONE, 0);
        }
        return cond;
    }
    case SW_SK_ENUM: {
        if (!sw_is_enum(p, type))
            cf_die(n->line, "swift: enum case pattern requires an enum value");
        SwEnum *en = &p->enums[p->types[type].ref];
        if (n->case_idx < 0 || n->case_idx >= en->ncases)
            cf_die(n->line, "swift: bad enum case in switch");
        SwEnumCase *ec = &en->cases[n->case_idx];
        if (value.n != 1 + en->payload_nvals)
            cf_die(n->line, "swift: malformed payload enum value in switch");
        if (n->child_count != ec->nfields)
            cf_die(n->line, "swift: enum payload pattern arity mismatch");
        uint16_t cond = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, value.w[0],
                                sw_const(ec->value), WIRE_NONE, 0);
        for (int fi = 0; fi < ec->nfields; fi++) {
            int ft = ec->field_types[fi];
            int fn = sw_type_nvals(p, ft);
            SwVal fv;
            memset(&fv, 0, sizeof(fv));
            fv.type = ft;
            fv.n = fn;
            for (int j = 0; j < fn; j++)
                fv.w[j] = value.w[1 + ec->field_off[fi] + j];
            uint16_t sub = sw_match_pattern(p, sp, n->child[fi], ft, fv, binds);
            cond = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, cond, sub, WIRE_NONE, 0);
        }
        return cond;
    }
    }
    cf_die(n->line, "swift: invalid switch pattern node");
    return sw_const(0);
}

static void sw_switch(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* switch */
    SwVal scrut = sw_expr(p, 1);
    if (scrut.type < 0)
        cf_die(line, "swift: switch value has no type");
    if (scrut.n < 1 || sw_is_struct(p, scrut.type))
        cf_die(line, "swift: switch requires a scalar, enum or optional value");
    if (sw_is_array(p, scrut.type))
        cf_die(line, "swift: switch on an array is not in the S6a subset");
    if (sw_is_range(p, scrut.type))
        cf_die(line, "swift: switch on a range is not in the S6c subset");
    if (sw_is_bool(p, scrut.type))
        cf_die(line, "swift: switch on Bool is not in the subset");
    if (sw_is_string(p, scrut.type))
        cf_die(line, "swift: switch on a String is not in the S7a subset");
    uint32_t end_label = cf_new_label(line);
    if (p->break_depth == SW_MAX_BREAK)
        cf_die(line, "swift: nested switch/while too deep");
    p->break_labels[p->break_depth++] = end_label;
    sw_expect_sym(p, "{");
    int saw_default = 0;
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        if (p->lex.t.kind == SW_EOF)
            cf_die(line, "swift: unterminated switch");
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "case")) {
            if (saw_default) cf_die(p->lex.t.line, "swift: 'default' must be last in switch");
            int cline = p->lex.t.line;
            sw_next(&p->lex);
            uint32_t body = cf_new_label(cline);
            uint32_t next = cf_new_label(cline);
            SwSPat spat;
            memset(&spat, 0, sizeof(spat));
            int npats = 0, bind_pat = -1;
            SwBindings binds;
            memset(&binds, 0, sizeof(binds));
            for (;;) {
                if (npats == SW_MAX_FIELDS)
                    cf_die(cline, "swift: too many patterns in one case");
                int root = sw_switch_pattern(p, &spat, scrut.type, 0);
                SwBindings pb;
                memset(&pb, 0, sizeof(pb));
                uint16_t cond = sw_match_pattern(p, &spat, root, scrut.type,
                                                 scrut, &pb);
                if (pb.count > 0) {
                    if (bind_pat >= 0)
                        cf_die(cline, "swift: only one pattern with bindings per case");
                    bind_pat = npats;
                    binds = pb;
                }
                sw_node(OP_BRNZ, 0, 0, cond, WIRE_NONE, WIRE_NONE, (int32_t)body);
                npats++;
                if (!sw_accept_sym(p, ",")) break;
            }
            sw_expect_sym(p, ":");
            sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)body);
            unsigned saved_vars = p->var_count;
            if (bind_pat >= 0) {
                for (int bi = 0; bi < binds.count; bi++) {
                    SwBinding *b = &binds.items[bi];
                    sw_add_local(p, b->name, b->type, b->val, cline);
                }
            }
            while (!(p->lex.t.kind == SW_ID &&
                     (!strcmp(p->lex.t.text, "case") || !strcmp(p->lex.t.text, "default"))) &&
                   !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
                if (p->lex.t.kind == SW_EOF)
                    cf_die(cline, "swift: unterminated case");
                sw_stmt(p);
            }
            p->var_count = saved_vars;
            sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end_label);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "default")) {
            if (saw_default) cf_die(p->lex.t.line, "swift: duplicate default");
            saw_default = 1;
            sw_next(&p->lex);
            sw_expect_sym(p, ":");
            while (!(p->lex.t.kind == SW_ID &&
                     (!strcmp(p->lex.t.text, "case") || !strcmp(p->lex.t.text, "default"))) &&
                   !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
                if (p->lex.t.kind == SW_EOF)
                    cf_die(line, "swift: unterminated default");
                sw_stmt(p);
            }
            continue;
        }
        cf_die(p->lex.t.line, "swift: expected 'case' or 'default' in switch");
    }
    sw_expect_sym(p, "}");
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end_label);
    p->break_depth--;
}

static void sw_async_let_stmt(SwiftParser *p, int line) {
    if (!p->in_top_level)
        cf_die(line, "swift: async let is only supported at top level in the S5d subset");
    sw_next(&p->lex);                       /* let */
    if (p->lex.t.kind != SW_ID)
        cf_die(p->lex.t.line, "swift: expected a name after 'async let'");
    char name[48];
    int nline = p->lex.t.line;
    snprintf(name, sizeof(name), "%s", p->lex.t.text);
    sw_next(&p->lex);
    if (sw_accept_sym(p, ":")) {
        int declared = sw_parse_type(p);
        if (declared != SW_TYPE_INT)
            cf_die(nline, "swift: async let value must be Int in the S5d subset");
    }
    sw_expect_sym(p, "=");
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "await"))
        sw_next(&p->lex);
    if (p->lex.t.kind != SW_ID)
        cf_die(nline, "swift: async let initializer must be an actor method call");
    SwToken recv = p->lex.t;
    SwVar *rv = sw_find_var(p, recv.text);
    if (!rv || !sw_is_actor(p, rv->type))
        cf_die(recv.line, "swift: async let initializer must be an actor method call");
    if (rv->is_pending)
        cf_die(recv.line, "swift: async let value '%s' must be awaited with 'await'",
               rv->name);
    sw_next(&p->lex);
    if (!sw_accept_sym(p, "."))
        cf_die(recv.line, "swift: async let initializer must be an actor method call");
    if (p->lex.t.kind != SW_ID)
        cf_die(recv.line, "swift: expected an actor method name");
    char mname[48];
    int mline = p->lex.t.line;
    snprintf(mname, sizeof(mname), "%s", p->lex.t.text);
    sw_next(&p->lex);
    SwActor *ac = &p->actors[p->types[rv->type].ref];
    int mi = sw_actor_method_index(ac, mname);
    if (mi < 0)
        cf_die(mline, "swift: actor '%s' has no method '%s'", ac->name, mname);
    if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")))
        cf_die(mline, "swift: async let initializer must be an actor method call");
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, mline);
    SwFunc *m = &ac->methods[mi];
    uint16_t flat[64];
    sw_actor_prepare_args(p, ac, m, args, nargs, mline, flat);
    if (p->lex.t.kind == SW_SYM) {
        const char *tail = p->lex.t.text;
        if (!strcmp(tail, ".") || !strcmp(tail, "+") || !strcmp(tail, "-") ||
            !strcmp(tail, "*") || !strcmp(tail, "/") || !strcmp(tail, "%") ||
            !strcmp(tail, "==") || !strcmp(tail, "!=") || !strcmp(tail, "<") ||
            !strcmp(tail, "<=") || !strcmp(tail, ">") || !strcmp(tail, ">=") ||
            !strcmp(tail, "&&") || !strcmp(tail, "||") || !strcmp(tail, "??"))
            cf_die(mline, "swift: async let initializer must be a single actor method call");
    }
    if (p->pending_count >= SW_MAX_PENDING)
        cf_die(line, "swift: at most %d async let calls are supported in the S5d subset",
               SW_MAX_PENDING);
    if (p->var_count == SW_MAX_VARS)
        cf_die(nline, "swift: too many variables");
    int sid = p->pending_count++;
    if (p->loop_depth > 0)
        sw_actor_wait_slot_if_pending(p, sid, line);
    sw_write_slot(p->pending_token_slot[sid], sw_const(0));
    sw_write_slot(p->pending_ready_slot[sid], sw_const(0));
    sw_write_slot(p->pending_result_slot[sid], sw_const(0));
    uint16_t token = sw_actor_next_token(p);
    sw_write_slot(p->pending_token_slot[sid], token);
    uint16_t handle = sw_actor_norm(sw_read_slot(rv->slots[0]), 64, false);
    sw_actor_send_method(p, ac, mi + 1, handle, flat, nargs, token, mline);
    (void)sw_accept_sym(p, ";");
    SwVar *v = &p->vars[p->var_count++];
    memset(v, 0, sizeof(*v));
    snprintf(v->name, sizeof(v->name), "%s", name);
    v->type = SW_TYPE_INT;
    v->n = 1;
    v->slots[0] = p->pending_result_slot[sid];
    v->is_pending = 1;
    v->pending_id = sid;
}

static void sw_for(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* for */
    if (p->lex.t.kind != SW_ID)
        cf_die(line, "swift: expected a loop variable after 'for'");
    char name[48];
    snprintf(name, sizeof(name), "%s", p->lex.t.text);
    sw_next(&p->lex);
    if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "in")))
        cf_die(line, "swift: expected 'in' in for loop");
    sw_next(&p->lex);
    SwVal iter = sw_expr(p, 1);
    if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")))
        cf_die(line, "swift: for loop body must be a block");
    unsigned saved_vars = p->var_count;
    if (sw_is_range(p, iter.type)) {
        uint16_t lo = sw_range_bound(p, iter, 0, "range start", line);
        uint16_t hi = sw_range_bound(p, iter, 1, "range end", line);
        int inclusive = p->types[iter.type].inner != 0;
        SwVal init;
        memset(&init, 0, sizeof(init));
        init.type = SW_TYPE_INT;
        init.n = 1;
        init.w[0] = lo;
        sw_add_local(p, name, SW_TYPE_INT, init, line);
        SwVar *iv = sw_var(p, name, line);
        uint32_t start_label = cf_new_label(line);
        uint32_t end_label = cf_new_label(line);
        if (p->break_depth == SW_MAX_BREAK)
            cf_die(line, "swift: nested loop/switch too deep");
        p->break_labels[p->break_depth++] = end_label;
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)start_label);
        uint16_t cur = sw_read_slot(iv->slots[0]);
        uint16_t cond = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL,
                                inclusive ? CC_LE : CC_LT,
                                cur, hi, WIRE_NONE, 0);
        sw_node(OP_BRZ, 0, 0, cond, WIRE_NONE, WIRE_NONE,
                (int32_t)end_label);
        sw_block(p);
        p->break_depth--;
        uint16_t cur2 = sw_read_slot(iv->slots[0]);
        uint16_t next = sw_node(OP_ADD, FLAG_PURE, 0, cur2, sw_const(1),
                                WIRE_NONE, 0);
        sw_write_slot(iv->slots[0], next);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)start_label);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)end_label);
        p->var_count = saved_vars;
        return;
    }
    if (sw_is_array(p, iter.type)) {
        if (iter.n != 2) cf_die(line, "swift: malformed array in for loop");
        unsigned idx_slot = sw_new_slot(p->core);
        sw_write_slot(idx_slot, sw_const(0));
        uint32_t start_label = cf_new_label(line);
        uint32_t end_label = cf_new_label(line);
        if (p->break_depth == SW_MAX_BREAK)
            cf_die(line, "swift: nested loop/switch too deep");
        p->break_labels[p->break_depth++] = end_label;
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)start_label);
        uint16_t idx = sw_read_slot(idx_slot);
        uint16_t cond = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                                idx, iter.w[1], WIRE_NONE, 0);
        sw_node(OP_BRZ, 0, 0, cond, WIRE_NONE, WIRE_NONE,
                (int32_t)end_label);
        uint16_t addr = sw_array_elem_addr(p, iter.w[0], idx, line);
        uint16_t word = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(),
                                addr, WIRE_NONE, WIRE_NONE, 0);
        unsigned before_bind = p->var_count;
        if (strcmp(name, "_")) {
            SwVal item;
            memset(&item, 0, sizeof(item));
            item.type = SW_TYPE_INT;
            item.n = 1;
            item.w[0] = word;
            sw_add_local(p, name, SW_TYPE_INT, item, line);
        }
        sw_block(p);
        p->break_depth--;
        p->var_count = before_bind;
        uint16_t next = sw_node(OP_ADD, FLAG_PURE, 0, idx, sw_const(1),
                                WIRE_NONE, 0);
        sw_write_slot(idx_slot, next);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)start_label);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)end_label);
        p->var_count = saved_vars;
        return;
    }
    cf_die(line, "swift: for loop requires a range or array value");
}

/* S12: assignment statements whose lvalue chain uses force-unwrap (possibly
 * with fields/subscripts) need the lvalue descriptor before evaluating the
 * RHS. A small lexer lookahead selects that path without disturbing the
 * existing direct-variable assignment fast paths. */
static int sw_new_lvalue_ahead(const SwLexer *lex) {
    SwLexer tmp = *lex;
    if (tmp.t.kind != SW_ID) return 0;
    sw_next(&tmp);
    int saw_field = 0, saw_bang = 0, saw_subscript = 0;
    for (;;) {
        if (tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, ".")) {
            sw_next(&tmp);
            if (tmp.t.kind != SW_ID && tmp.t.kind != SW_INT) return 0;
            saw_field = 1;
            sw_next(&tmp);
            continue;
        }
        if (tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, "!")) {
            saw_bang = 1;
            sw_next(&tmp);
            continue;
        }
        if (tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, "[")) {
            saw_subscript = 1;
            int depth = 0;
            do {
                if (tmp.t.kind == SW_EOF) return 0;
                if (tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, "[")) depth++;
                if (tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, "]")) depth--;
                sw_next(&tmp);
            } while (depth > 0);
            continue;
        }
        break;
    }
    if (tmp.t.kind != SW_SYM) return 0;
    if (!strcmp(tmp.t.text, "="))
        return saw_bang || (saw_field && saw_subscript);
    if (!strcmp(tmp.t.text, "+=") || !strcmp(tmp.t.text, "-=") ||
        !strcmp(tmp.t.text, "*=") || !strcmp(tmp.t.text, "/="))
        return saw_bang || saw_field;
    return 0;
}

/* Parse a field/force-unwrap lvalue chain, returning the loaded current value
 * plus its slot or indirect-memory destination descriptor. */
static SwVal sw_parse_place_base(SwiftParser *p, int *saw_field, int *saw_bang) {
    if (p->lex.t.kind != SW_ID)
        cf_die(p->lex.t.line, "swift: expected a variable in assignment");
    SwToken name = p->lex.t;
    SwVar *plain = sw_find_var(p, name.text);
    if (!plain) cf_die(name.line, "swift: unknown variable '%s'", name.text);
    if (plain->is_pending)
        cf_die(name.line, "swift: cannot assign to async let value '%s'", plain->name);
    SwVal v = sw_read_var(p, plain);
    sw_next(&p->lex);
    for (;;) {
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "!")) {
            int line = p->lex.t.line;
            sw_next(&p->lex);
            if (!sw_is_optional(p, v.type))
                cf_die(line, "swift: postfix '!' requires an optional value");
            int inner = p->types[v.type].inner;
            int n = sw_type_nvals(p, inner);
            if (v.n != 1 + n)
                cf_die(line, "swift: optional value has the wrong shape");
            SwVal out;
            memset(&out, 0, sizeof(out));
            out.type = inner;
            out.n = n;
            for (int i = 0; i < n; i++) out.w[i] = v.w[1 + i];
            if (v.lv_var) {
                out.lv_var = v.lv_var;
                out.lv_off = v.lv_off + 1;
            }
            if (v.lv_mem) {
                out.lv_mem = 1;
                out.lv_base = v.lv_base;
                out.lv_byte_off = v.lv_byte_off + 8;
            }
            v = out;
            *saw_bang = 1;
            continue;
        }
        if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "."))) break;
        int line = p->lex.t.line;
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID && p->lex.t.kind != SW_INT)
            cf_die(line, "swift: expected a field name after '.'");
        char field[48];
        snprintf(field, sizeof(field), "%s", p->lex.t.text);
        sw_next(&p->lex);
        if (sw_is_struct(p, v.type)) {
            SwStruct *sd = &p->structs[p->types[v.type].ref];
            int fi = -1;
            for (int i = 0; i < sd->nfields; i++)
                if (!strcmp(sd->fields[i].name, field)) { fi = i; break; }
            if (fi < 0)
                cf_die(line, "swift: struct '%s' has no field '%s'", sd->name, field);
            int fn = sw_type_nvals(p, sd->fields[fi].type);
            SwVal out;
            memset(&out, 0, sizeof(out));
            out.type = sd->fields[fi].type;
            out.n = fn;
            for (int j = 0; j < fn; j++)
                out.w[j] = v.w[sd->field_off[fi] + j];
            if (v.lv_var) {
                out.lv_var = v.lv_var;
                out.lv_off = v.lv_off + sd->field_off[fi];
            }
            if (v.lv_mem) {
                out.lv_mem = 1;
                out.lv_base = v.lv_base;
                out.lv_byte_off = v.lv_byte_off + sd->field_off[fi] * 8;
            }
            v = out;
        } else if (sw_is_class(p, v.type)) {
            if (v.n != 1) cf_die(line, "swift: malformed class value");
            SwClass *cd = &p->classes[p->types[v.type].ref];
            int fi = sw_class_field_index(cd, field);
            if (fi < 0)
                cf_die(line, "swift: class '%s' has no field '%s'", cd->name, field);
            uint16_t obj = v.w[0];
            v = sw_class_load_field(p, cd, fi, obj, line);
            v.lv_mem = 1;
            v.lv_base = obj;
            v.lv_byte_off = cd->field_off[fi] * 8;
        } else {
            cf_die(line, "swift: member assignment on a non-struct value");
        }
        *saw_field = 1;
    }
    return v;
}

static void sw_stmt(SwiftParser *p) {
    SwToken tok = p->lex.t;
    if (tok.kind == SW_SYM && !strcmp(tok.text, ";")) {
        sw_next(&p->lex);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "async")) {
        SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
        sw_next(&p->lex);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "let")) {
            sw_async_let_stmt(p, tok.line);
            return;
        }
        p->lex.pos = save.pos;
        p->lex.line = save.line;
        p->lex.t = save.t;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "return")) {
        sw_next(&p->lex);
        if (p->lex.t.kind == SW_EOF ||
            (p->lex.t.kind == SW_SYM &&
             (!strcmp(p->lex.t.text, ";") || !strcmp(p->lex.t.text, "}")))) {
            (void)sw_accept_sym(p, ";");
            sw_emit_return(p, 0, (SwVal){0}, tok.line);
            return;
        }
        SwVal value = sw_expr(p, 1);
        (void)sw_accept_sym(p, ";");
        sw_emit_return(p, 1, value, tok.line);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "if")) {
        sw_next(&p->lex);
        sw_if(p);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "switch")) {
        sw_switch(p);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "break")) {
        sw_next(&p->lex);
        (void)sw_accept_sym(p, ";");
        if (p->break_depth == 0)
            cf_die(tok.line, "swift: 'break' outside a loop or switch");
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)p->break_labels[p->break_depth - 1]);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "for")) {
        sw_for(p);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "while")) {
        sw_next(&p->lex);
        uint32_t start = cf_new_label(tok.line);
        uint32_t end = cf_new_label(tok.line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)start);
        unsigned saved = p->var_count;
        sw_condition_clauses(p, end);
        if (p->break_depth == SW_MAX_BREAK)
            cf_die(tok.line, "swift: nested switch/while too deep");
        p->break_labels[p->break_depth++] = end;
        p->loop_depth++;
        sw_block(p);
        p->loop_depth--;
        p->break_depth--;
        p->var_count = saved;
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)start);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        return;
    }
    if (tok.kind == SW_ID && (!strcmp(tok.text, "let") || !strcmp(tok.text, "var"))) {
        sw_next(&p->lex);
        int line = p->lex.t.line;
        SwPat pat;
        memset(&pat, 0, sizeof(pat));
        int root = sw_parse_pattern(p, &pat);
        int declared = -1;
        if (sw_accept_sym(p, ":")) declared = sw_parse_type(p);
        sw_expect_sym(p, "=");
        SwVal value = sw_expr(p, 1);
        if (value.type == SW_TYPE_VOID)
            cf_die(line, "swift: a Void array method result cannot be assigned");
        if (declared >= 0) {
            value = sw_convert(p, value, declared, line);
            if (sw_is_array(p, declared) && sw_is_array(p, value.type))
                declared = value.type;
        } else {
            if (value.type < 0)
                cf_die(line, "swift: cannot infer the type of 'nil'/'.none'/'.some(nil)'");
            if (pat.nodes[root].kind == 1 && !sw_is_struct(p, value.type))
                cf_die(line, "swift: tuple pattern requires a tuple value");
            declared = value.type;
        }
        (void)sw_accept_sym(p, ";");
        if (value.type == -2) cf_die(line, "swift: invalid initializer");
        sw_bind_pattern(p, &pat, root, value, declared, line);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "print")) {
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        SwVal values[16];
        int nvalues = 0;
        if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
            for (;;) {
                if (nvalues == 16) cf_die(tok.line, "swift: too many print arguments");
                values[nvalues++] = sw_expr(p, 1);
                if (!sw_accept_sym(p, ",")) break;
            }
        }
        sw_expect_sym(p, ")");
        (void)sw_accept_sym(p, ";");
        int has_string = 0;
        for (int i = 0; i < nvalues; i++)
            if (sw_is_string(p, values[i].type)) has_string = 1;
        for (int i = 0; i < nvalues; i++) {
            if (i > 0) {
                if (has_string) sw_emit_putchar(p, sw_const(' '));
                else sw_print_text(p, " ");
            }
            sw_print_value(p, values[i].type, values[i], tok.line);
        }
        if (has_string) sw_emit_putchar(p, sw_const('\n'));
        else sw_print_text(p, "\n");
        return;
    }
    if (tok.kind == SW_SYM && !strcmp(tok.text, "(") &&
        sw_pattern_assign_ahead(&p->lex)) {
        SwPat pat;
        memset(&pat, 0, sizeof(pat));
        int root = sw_parse_pattern(p, &pat);
        sw_expect_sym(p, "=");
        SwVal value = sw_expr(p, 1);
        (void)sw_accept_sym(p, ";");
        if (value.type < 0)
            cf_die(tok.line, "swift: cannot assign an untyped optional value");
        sw_assign_pattern(p, &pat, root, value, value.type, tok.line);
        return;
    }
    /* S12: force-unwrapped/field/subscript lvalue chains. */
    if (tok.kind == SW_ID && sw_new_lvalue_ahead(&p->lex)) {
        int saw_field = 0, saw_bang = 0;
        SwVal lv = sw_parse_place_base(p, &saw_field, &saw_bang);
        SwVar *rootv = sw_find_var(p, tok.text);
        if (p->in_value_method && !p->in_mutating_method && rootv &&
            (sw_is_struct(p, rootv->type) || sw_is_enum(p, rootv->type)))
            cf_die(tok.line,
                   "swift: mutating self in struct/enum methods requires 'mutating'");
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "[")) {
            int line = p->lex.t.line;
            sw_next(&p->lex);
            SwVal index = sw_expr(p, 1);
            sw_expect_sym(p, "]");
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "=")) {
                sw_next(&p->lex);
                SwVal value = sw_expr(p, 1);
                (void)sw_accept_sym(p, ";");
                sw_array_assign_lvalue(p, lv, index, value, line);
                return;
            }
            if (p->lex.t.kind == SW_SYM &&
                (!strcmp(p->lex.t.text, "+=") || !strcmp(p->lex.t.text, "-=") ||
                 !strcmp(p->lex.t.text, "*=") || !strcmp(p->lex.t.text, "/=")))
                cf_die(p->lex.t.line,
                       "swift: array element compound assignment is not in the S6a subset");
            cf_die(line, "swift: expected '=' after lvalue subscript");
        }
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "=")) {
            int line = p->lex.t.line;
            sw_next(&p->lex);
            SwVal value = sw_expr(p, 1);
            (void)sw_accept_sym(p, ";");
            sw_lv_store_value(p, lv, value, line);
            return;
        }
        if (p->lex.t.kind == SW_SYM &&
            (!strcmp(p->lex.t.text, "+=") || !strcmp(p->lex.t.text, "-=") ||
             !strcmp(p->lex.t.text, "*=") || !strcmp(p->lex.t.text, "/="))) {
            int line = p->lex.t.line;
            char op[4];
            snprintf(op, sizeof(op), "%s", p->lex.t.text);
            sw_next(&p->lex);
            SwVal rhs = sw_expr(p, 1);
            (void)sw_accept_sym(p, ";");
            if (sw_is_string(p, lv.type)) {
                if (strcmp(op, "+=") != 0)
                    cf_die(line, "swift: operator '%s' is not supported for String in the S7e subset", op);
                SwVal add = sw_convert(p, rhs, SW_TYPE_STRING, line);
                if (add.n != 2) cf_die(line, "swift: malformed String value");
                SwVal sum = sw_string_concat(p, lv, add, line);
                sw_lv_store_value(p, lv, sum, line);
                return;
            }
            if (lv.type == SW_TYPE_INT) {
                uint16_t a = sw_int_wire(p, lv, op, line);
                SwVal rv = sw_convert(p, rhs, SW_TYPE_INT, line);
                uint16_t b = sw_int_wire(p, rv, op, line);
                SwVal result;
                memset(&result, 0, sizeof(result));
                result.type = SW_TYPE_INT;
                result.n = 1;
                if (!strcmp(op, "+="))
                    result.w[0] = sw_node(OP_ADD, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
                else if (!strcmp(op, "-="))
                    result.w[0] = sw_node(OP_SUB, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
                else if (!strcmp(op, "*="))
                    result.w[0] = sw_node(OP_MUL, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
                else
                    result.w[0] = sw_node(OP_SDIV, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
                sw_lv_store_value(p, lv, result, line);
                return;
            }
            cf_die(line, "swift: compound assignment requires an Int or String lvalue");
        }
        cf_die(tok.line, "swift: expected assignment after lvalue");
    }
    /* Assignment (possibly to a nested/tuple field) or expression statement. */
    if (tok.kind == SW_ID) {
        SwSave array_save = {p->lex.pos, p->lex.line, p->lex.t};
        SwToken array_name = p->lex.t;
        sw_next(&p->lex);
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "[")) {
            SwVar *av = sw_find_var(p, array_name.text);
            if (av) {
                if (!sw_is_array(p, av->type))
                    cf_die(array_name.line, "swift: subscript requires an array value");
                int sline = p->lex.t.line;
                sw_next(&p->lex);
                SwVal index = sw_expr(p, 1);
                sw_expect_sym(p, "]");
                if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "=")) {
                    sw_next(&p->lex);
                    SwVal value = sw_expr(p, 1);
                    (void)sw_accept_sym(p, ";");
                    index = sw_convert(p, index, SW_TYPE_INT, sline);
                    value = sw_convert(p, value, SW_TYPE_INT, sline);
                    uint16_t iw = sw_int_wire(p, index, "array subscript", sline);
                    uint16_t vw = sw_int_wire(p, value, "array element", sline);
                    int capacity = p->types[av->type].inner;
                    sw_array_check_index(p, capacity, index, sline);
                    uint8_t aux = sw_mem_aux_i64();
                    uint16_t base = sw_read_slot(av->slots[0]);
                    uint16_t addr = sw_array_elem_addr(p, base, iw, sline);
                    sw_node(OP_MEM_ST, 0, aux, addr, WIRE_NONE, vw, 0);
                    return;
                }
                if (p->lex.t.kind == SW_SYM &&
                    (!strcmp(p->lex.t.text, "+=") || !strcmp(p->lex.t.text, "-=") ||
                     !strcmp(p->lex.t.text, "*=") || !strcmp(p->lex.t.text, "/=")))
                    cf_die(p->lex.t.line,
                           "swift: array element compound assignment is not in the S6a subset");
            }
            p->lex.pos = array_save.pos;
            p->lex.line = array_save.line;
            p->lex.t = array_save.t;
        } else {
            p->lex.pos = array_save.pos;
            p->lex.line = array_save.line;
            p->lex.t = array_save.t;
        }
        SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
        SwToken name = p->lex.t;
        sw_next(&p->lex);
        char path[SW_MAX_FIELDS][48];
        int path_n = 0;
        int path_line = name.line;
        int ok = 1;
        while (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
            path_line = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID && p->lex.t.kind != SW_INT) { ok = 0; break; }
            if (path_n == SW_MAX_FIELDS) { ok = 0; break; }
            snprintf(path[path_n], sizeof(path[0]), "%s", p->lex.t.text);
            path_n++;
            sw_next(&p->lex);
        }
        if (ok && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "=")) {
            sw_next(&p->lex);
            SwVal value = sw_expr(p, 1);
            (void)sw_accept_sym(p, ";");
            SwVar *v = sw_var(p, name.text, name.line);
            if (v->is_pending)
                cf_die(name.line, "swift: cannot assign to async let value '%s'", v->name);
            if (sw_is_string(p, v->type)) {
                if (path_n != 0)
                    cf_die(path_line, "swift: String members are not assignable in S7a");
                value = sw_convert(p, value, v->type, path_line);
                if (value.n != 2)
                    cf_die(path_line, "swift: malformed String value");
                sw_string_store(p, v, value, path_line);
                return;
            }
            if (sw_is_array(p, v->type)) {
                if (path_n != 0)
                    cf_die(path_line, "swift: array members are not assignable in S6a");
                value = sw_convert(p, value, v->type, path_line);
                sw_array_store(p, v, value, path_line);
                return;
            }
            if (sw_optional_aggregate_leaf(p, v->type) >= 0) {
                if (path_n != 0)
                    cf_die(path_line, "swift: optional members are not assignable");
                sw_store_optional_aggregate(p, v, value, path_line);
                return;
            }
            if (p->in_value_method && !p->in_mutating_method &&
                !strcmp(name.text, "self") &&
                (sw_is_struct(p, v->type) || sw_is_enum(p, v->type)))
                cf_die(path_line,
                       "swift: mutating self in struct/enum methods requires 'mutating'");
            if (sw_is_protocol(p, v->type)) {
                SwProtocol *pr = &p->protocols[p->types[v->type].ref];
                if (path_n == 0) {
                    value = sw_convert(p, value, v->type, path_line);
                    if (value.n != 2)
                        cf_die(path_line, "swift: assigned protocol value has the wrong shape");
                    for (int j = 0; j < 2; j++)
                        sw_write_slot(v->slots[j], value.w[j]);
                    return;
                }
                if (path_n == 1) {
                    int pi = sw_protocol_prop_index(pr, path[0]);
                    if (pi < 0)
                        cf_die(path_line, "swift: protocol '%s' has no property '%s'",
                               pr->name, path[0]);
                    SwProtoProp *prop = &pr->props[pi];
                    if (!prop->is_settable)
                        cf_die(path_line, "swift: protocol property '%s.%s' is get-only",
                               pr->name, prop->name);
                    value = sw_convert(p, value, prop->type, path_line);
                    if (value.n != sw_type_nvals(p, prop->type))
                        cf_die(path_line, "swift: assigned protocol property has the wrong shape");
                    SwVal receiver;
                    memset(&receiver, 0, sizeof(receiver));
                    receiver.type = v->type;
                    receiver.n = 2;
                    receiver.w[0] = sw_read_slot(v->slots[0]);
                    receiver.w[1] = sw_read_slot(v->slots[1]);
                    receiver.lv_var = v;
                    receiver.lv_off = 0;
                    uint16_t new_ptr = sw_proto_set_property(p, pr, prop, receiver,
                                                             value, path_line);
                    sw_write_slot(v->slots[0], receiver.w[0]);
                    sw_write_slot(v->slots[1], new_ptr);
                    return;
                }
                cf_die(path_line,
                       "swift: nested protocol property assignment is not in the S4c subset");
            }
            if (sw_is_actor(p, v->type) && path_n > 0) {
                if (!p->in_actor_method || strcmp(name.text, "self") != 0)
                    cf_die(path_line, "swift: actor fields are isolated; mutate them only inside actor methods");
                SwActor *ac = &p->actors[p->types[v->type].ref];
                int off = 0;
                int cur_type = v->type;
                for (int i = 0; i < path_n; i++) {
                    if (i == 0) {
                        int fi = sw_actor_field_index(ac, path[i]);
                        if (fi < 0)
                            cf_die(path_line, "swift: actor '%s' has no field '%s'",
                                   ac->name, path[i]);
                        off += ac->field_off[fi];
                        cur_type = ac->fields[fi].type;
                    } else if (sw_is_struct(p, cur_type)) {
                        SwStruct *sd = &p->structs[p->types[cur_type].ref];
                        int fi = -1;
                        for (int j = 0; j < sd->nfields; j++)
                            if (!strcmp(sd->fields[j].name, path[i])) { fi = j; break; }
                        if (fi < 0)
                            cf_die(path_line, "swift: struct '%s' has no field '%s'",
                                   sd->name, path[i]);
                        off += sd->field_off[fi];
                        cur_type = sd->fields[fi].type;
                    } else {
                        cf_die(path_line, "swift: field assignment on a non-aggregate value");
                    }
                }
                value = sw_convert(p, value, cur_type, path_line);
                int vn = sw_type_nvals(p, cur_type);
                if (value.n != vn)
                    cf_die(path_line, "swift: assigned value has the wrong shape");
                for (int j = 0; j < vn; j++)
                    sw_write_slot(v->slots[off + j], value.w[j]);
                return;
            }
            if (sw_is_class(p, v->type) && path_n > 0) {
                uint16_t base = sw_read_slot(v->slots[0]);
                int byte_off = 0;
                int cur_type = v->type;
                for (int i = 0; i < path_n; i++) {
                    if (sw_is_class(p, cur_type)) {
                        SwClass *cd = &p->classes[p->types[cur_type].ref];
                        int fi = sw_class_field_index(cd, path[i]);
                        if (fi < 0)
                            cf_die(path_line, "swift: class '%s' has no field '%s'",
                                   cd->name, path[i]);
                        byte_off += cd->field_off[fi] * 8;
                        cur_type = cd->fields[fi].type;
                        if (i + 1 < path_n && sw_is_class(p, cur_type)) {
                            uint8_t aux = sw_mem_aux_i64();
                            base = sw_node(OP_MEM_LD, FLAG_PURE, aux, base,
                                           WIRE_NONE, WIRE_NONE, byte_off);
                            byte_off = 0;
                        }
                    } else if (sw_is_struct(p, cur_type)) {
                        SwStruct *sd = &p->structs[p->types[cur_type].ref];
                        int fi = -1;
                        for (int j = 0; j < sd->nfields; j++)
                            if (!strcmp(sd->fields[j].name, path[i])) { fi = j; break; }
                        if (fi < 0)
                            cf_die(path_line, "swift: struct '%s' has no field '%s'",
                                   sd->name, path[i]);
                        byte_off += sd->field_off[fi] * 8;
                        cur_type = sd->fields[fi].type;
                        if (i + 1 < path_n && sw_is_class(p, cur_type)) {
                            uint8_t aux = sw_mem_aux_i64();
                            base = sw_node(OP_MEM_LD, FLAG_PURE, aux, base,
                                           WIRE_NONE, WIRE_NONE, byte_off);
                            byte_off = 0;
                        }
                    } else {
                        cf_die(path_line, "swift: field assignment on a non-aggregate value");
                    }
                }
                value = sw_convert(p, value, cur_type, path_line);
                int vn = sw_type_nvals(p, cur_type);
                if (value.n != vn)
                    cf_die(path_line, "swift: assigned value has the wrong shape");
                value = sw_copy_aggregate_field(p, value, cur_type, path_line);
                uint8_t aux = sw_mem_aux_i64();
                for (int j = 0; j < vn; j++)
                    sw_node(OP_MEM_ST, 0, aux, base, WIRE_NONE, value.w[j],
                            byte_off + j * 8);
                return;
            }
            int off = 0;
            int cur_type = v->type;
            for (int i = 0; i < path_n; i++) {
                if (!sw_is_struct(p, cur_type))
                    cf_die(path_line, "swift: field assignment on a non-aggregate value");
                SwStruct *sd = &p->structs[p->types[cur_type].ref];
                int fi = -1;
                for (int j = 0; j < sd->nfields; j++)
                    if (!strcmp(sd->fields[j].name, path[i])) { fi = j; break; }
                if (fi < 0)
                    cf_die(path_line, "swift: struct '%s' has no field '%s'", sd->name, path[i]);
                off += sd->field_off[fi];
                cur_type = sd->fields[fi].type;
            }
            value = sw_convert(p, value, cur_type, path_line);
            int vn = sw_type_nvals(p, cur_type);
            if (value.n != vn)
                cf_die(path_line, "swift: assigned value has the wrong shape");
            value = sw_copy_aggregate_field(p, value, cur_type, path_line);
            for (int j = 0; j < vn; j++)
                sw_write_slot(v->slots[off + j], value.w[j]);
            return;
        }
        if (ok && p->lex.t.kind == SW_SYM &&
            (!strcmp(p->lex.t.text, "+=") || !strcmp(p->lex.t.text, "-=") ||
             !strcmp(p->lex.t.text, "*=") || !strcmp(p->lex.t.text, "/="))) {
            int op_line = p->lex.t.line;
            const char *op = p->lex.t.text;
            if (path_n > 0)
                cf_die(op_line,
                       "swift: compound assignment on a field is not in the S10b subset");
            SwVar *sv = sw_find_var(p, name.text);
            if (sv && sw_is_string(p, sv->type)) {
                if (path_n != 0)
                    cf_die(op_line,
                           "swift: String members are not assignable in S7a");
                if (strcmp(op, "+=") != 0)
                    cf_die(op_line,
                           "swift: operator '%s' is not supported for String in the S7e subset",
                           op);
                sw_next(&p->lex);
                SwVal rhs = sw_expr(p, 1);
                (void)sw_accept_sym(p, ";");
                if (sv->is_pending)
                    cf_die(name.line,
                           "swift: cannot assign to async let value '%s'", sv->name);
                SwVal cur = sw_read_var(p, sv);
                SwVal add = sw_convert(p, rhs, sv->type, op_line);
                if (add.n != 2) cf_die(op_line, "swift: malformed String value");
                SwVal sum = sw_string_concat(p, cur, add, op_line);
                sw_string_store(p, sv, sum, op_line);
                return;
            }
        }
        p->lex.pos = save.pos;
        p->lex.line = save.line;
        p->lex.t = save.t;
    }
    (void)sw_expr(p, 1);
    (void)sw_accept_sym(p, ";");
}

/* --- definitions and top level ------------------------------------------ */

static int sw_parse_signature(SwiftParser *p, char params[16][48], int ptypes[16],
                              unsigned *out_nparams, int *out_ret, int line);
static void sw_skip_block(SwiftParser *p);
static void sw_store_callable(SwFunc *f, const char *name, unsigned core,
                              char params[16][48], int ptypes[16],
                              unsigned nparams, int ret_type, int flat);

static void sw_parse_protocol_constraints(SwiftParser *p, int *ncon,
                                          int constraints[SW_MAX_CONSTRAINTS],
                                          int line) {
    (void)line;
    for (;;) {
        if (p->lex.t.kind != SW_ID)
            cf_die(p->lex.t.line, "swift: expected a protocol name in generic constraint");
        char pn[48];
        int pline = p->lex.t.line;
        snprintf(pn, sizeof(pn), "%s", p->lex.t.text);
        sw_next(&p->lex);
        SwProtocol *pr = sw_protocol_find(p, pn);
        if (!pr)
            cf_die(pline, "swift: unknown protocol '%s' in generic constraint", pn);
        if (*ncon == SW_MAX_CONSTRAINTS)
            cf_die(pline, "swift: too many protocol constraints");
        int pi = (int)(pr - p->protocols);
        int dup = 0;
        for (int i = 0; i < *ncon; i++)
            if (constraints[i] == pi) dup = 1;
        if (!dup) constraints[(*ncon)++] = pi;
        if (!sw_accept_sym(p, "&")) break;
    }
}

/* S8d: parse `<T, U, ...>` with optional `: P & Q` constraints. */
static void sw_parse_type_param_list(SwiftParser *p, SwGeneric *g,
                                     const char *name, int line) {
    (void)name;
    sw_next(&p->lex);
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ">"))
        cf_die(line, "swift: generic function requires at least one type parameter");
    for (;;) {
        if (p->lex.t.kind != SW_ID)
            cf_die(p->lex.t.line, "swift: expected a generic type parameter name");
        char tn[48];
        snprintf(tn, sizeof(tn), "%s", p->lex.t.text);
        int tline = p->lex.t.line;
        sw_next(&p->lex);
        int ncon = 0;
        int con[SW_MAX_CONSTRAINTS];
        if (sw_accept_sym(p, ":"))
            sw_parse_protocol_constraints(p, &ncon, con, tline);
        if (g->ntypes == SW_MAX_GEN_PARAMS)
            cf_die(tline,
                   "swift: generic functions support at most %d type parameters in the S8a subset",
                   SW_MAX_GEN_PARAMS);
        for (int i = 0; i < g->ntypes; i++)
            if (!strcmp(g->tnames[i], tn))
                cf_die(tline, "swift: duplicate generic type parameter '%s'", tn);
        int idx = g->ntypes++;
        snprintf(g->tnames[idx], sizeof(g->tnames[0]), "%s", tn);
        g->nconstraints[idx] = ncon;
        for (int i = 0; i < ncon; i++) g->constraints[idx][i] = con[i];
        if (!sw_accept_sym(p, ",")) break;
    }
    sw_expect_sym(p, ">");
}

static void sw_parse_where_clause(SwiftParser *p, int ntypes,
                                  char tnames[SW_MAX_GEN_PARAMS][48],
                                  int nconstraints[SW_MAX_GEN_PARAMS],
                                  int constraints[SW_MAX_GEN_PARAMS][SW_MAX_CONSTRAINTS],
                                  int *neq, int *eq_lhs, int *eq_rhs, int line) {
    (void)tnames;
    if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "where")))
        return;
    sw_next(&p->lex);
    for (;;) {
        if (!(p->lex.t.kind == SW_ID ||
              (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "["))))
            cf_die(p->lex.t.line,
                   "swift: expected a generic type pattern after 'where'");
        int lhs = sw_parse_type(p);
        if (sw_accept_sym(p, ":")) {
            if (p->types[lhs].kind != SW_T_PARAM ||
                p->types[lhs].ref < 0 || p->types[lhs].ref >= ntypes)
                cf_die(line,
                       "swift: where protocol constraints must start with a generic type parameter");
            int k = p->types[lhs].ref;
            sw_parse_protocol_constraints(p, &nconstraints[k], constraints[k], line);
        } else if (sw_accept_sym(p, "==")) {
            if (*neq == SW_MAX_GEN_EQS)
                cf_die(line, "swift: too many where equality constraints");
            int rhs = sw_parse_type(p);
            eq_lhs[*neq] = lhs;
            eq_rhs[*neq] = rhs;
            (*neq)++;
        } else {
            cf_die(line,
                   "swift: where clauses support 'T: P' or 'T.Assoc == Type' constraints");
        }
        if (!sw_accept_sym(p, ",")) break;
    }
}

static void sw_declare_generic_method(SwiftParser *p, SwFunc *m,
                                      const char *name, int owner_kind,
                                      int owner_index, int method_index,
                                      int is_mutating, int line) {
    if (p->generic_count == SW_MAX_GENERICS)
        cf_die(line, "swift: too many generic methods");
    int gi = p->generic_count;
    SwGeneric *g = &p->generics[gi];
    memset(g, 0, sizeof(*g));
    snprintf(g->name, sizeof(g->name), "%s", name);
    g->line = line;
    g->owner_kind = owner_kind;
    g->owner_index = owner_index;
    g->method_index = method_index;
    g->is_mutating = is_mutating;
    sw_parse_type_param_list(p, g, name, line);
    p->generic_decl = gi;
    p->inout_allowed = 0;
    char params[16][48];
    int ptypes[16];
    unsigned nparams = 0;
    int ret_type = 0;
    (void)sw_parse_signature(p, params, ptypes, &nparams, &ret_type, line);
    sw_parse_where_clause(p, g->ntypes, g->tnames, g->nconstraints,
                          g->constraints, &g->neq, g->eq_lhs, g->eq_rhs,
                          line);
    p->generic_decl = -1;
    for (int k = 0; k < g->ntypes; k++) {
        int used = 0;
        for (unsigned i = 0; i < nparams; i++)
            if (sw_is_param(p, ptypes[i]) && p->types[ptypes[i]].ref == k)
                used = 1;
        if (!used)
            cf_die(line, "swift: cannot infer generic type parameter '%s' for '%s'",
                   g->tnames[k], name);
    }
    sw_store_callable(m, name, 0, params, ptypes, nparams, ret_type, 0);
    m->is_generic = 1;
    m->gen_index = gi;
    m->is_mutating = is_mutating;
    g->nparams = (int)nparams;
    for (unsigned i = 0; i < nparams; i++) {
        snprintf(g->pnames[i], sizeof(g->pnames[0]), "%s", params[i]);
        g->ptypes[i] = ptypes[i];
    }
    g->ret_type = ret_type;
    g->inout_mask = p->sig_inout_mask;
    SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
    g->body_pos = body.pos;
    g->body_line = body.line;
    g->body_tok = body.t;
    sw_skip_block(p);
    (void)sw_accept_sym(p, ";");
    p->generic_count++;
}

static void sw_parse_proto_list(SwiftParser *p, int *protos, int *nproto,
                                const char *kind, const char *name, int line) {
    for (;;) {
        if (p->lex.t.kind != SW_ID)
            cf_die(p->lex.t.line, "swift: expected a protocol name after ':'");
        char pname[48];
        int pline = p->lex.t.line;
        snprintf(pname, sizeof(pname), "%s", p->lex.t.text);
        sw_next(&p->lex);
        SwProtocol *pr = sw_protocol_find(p, pname);
        if (!pr) {
            if (!strcmp(kind, "class") &&
                (sw_class_find(p, pname) || sw_struct_find(p, pname) ||
                 sw_enum_find(p, pname)))
                cf_die(pline, "swift: class inheritance is not in the subset");
            cf_die(pline, "swift: unknown protocol '%s'", pname);
        }
        int pi = (int)(pr - p->protocols);
        for (int i = 0; i < *nproto; i++)
            if (protos[i] == pi)
                cf_die(pline, "swift: duplicate conformance to '%s'", pname);
        if (*nproto == SW_MAX_PROTOCOLS)
            cf_die(pline, "swift: too many protocol conformances in %s '%s'", kind, name);
        protos[(*nproto)++] = pi;
        if (!sw_accept_sym(p, ",")) break;
    }
    (void)line;
}

static int sw_methods_find(SwFunc *methods, int nmethods, const char *name) {
    for (int i = 0; i < nmethods; i++)
        if (!strcmp(methods[i].name, name)) return i;
    return -1;
}

static void sw_parse_typealias(SwiftParser *p, int *naliases,
                               char names[SW_MAX_TYPEALIASES][48],
                               int types[SW_MAX_TYPEALIASES], int owner_line) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* typealias */
    if (p->lex.t.kind != SW_ID)
        cf_die(line, "swift: expected a type alias name");
    char aname[48];
    snprintf(aname, sizeof(aname), "%s", p->lex.t.text);
    sw_next(&p->lex);
    for (int i = 0; i < *naliases; i++)
        if (!strcmp(names[i], aname))
            cf_die(line, "swift: duplicate typealias '%s'", aname);
    if (*naliases == SW_MAX_TYPEALIASES)
        cf_die(line, "swift: too many typealiases");
    sw_expect_sym(p, "=");
    int at = sw_parse_type(p);
    int idx = (*naliases)++;
    snprintf(names[idx], sizeof(names[0]), "%s", aname);
    types[idx] = at;
    (void)sw_accept_sym(p, ";");
    (void)owner_line;
}

static void sw_parse_gen_method(SwiftParser *p, SwGenMethod *gm,
                                const char *mname, int is_mutating, int line) {
    memset(gm, 0, sizeof(*gm));
    snprintf(gm->name, sizeof(gm->name), "%s", mname);
    gm->is_mutating = is_mutating;
    gm->line = line;
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
        /* S11b: replay this header when the enclosing generic type is
         * instantiated so outer parameters resolve to concrete types. */
        gm->is_generic = 1;
        SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
        gm->sig_pos = save.pos;
        gm->sig_line = save.line;
        gm->sig_tok = save.t;
        while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{"))) {
            if (p->lex.t.kind == SW_EOF)
                cf_die(line, "swift: unterminated generic method '%s'", mname);
            sw_next(&p->lex);
        }
        sw_skip_block(p);
        (void)sw_accept_sym(p, ";");
        return;
    }
    char params[16][48];
    int ptypes[16];
    unsigned nparams = 0;
    int ret_type = 0;
    (void)sw_parse_signature(p, params, ptypes, &nparams, &ret_type, line);
    if (p->generic_type_decl >= 0) {
        SwGenericType *gt = &p->gen_types[p->generic_type_decl];
        sw_parse_where_clause(p, gt->ntypes, gt->tnames, gt->nconstraints,
                              gt->constraints, &gt->neq, gt->eq_lhs, gt->eq_rhs,
                              line);
    } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "where")) {
        cf_die(p->lex.t.line, "swift: generic constraints are not in the S8a subset");
    }
    gm->nparams = (int)nparams;
    for (unsigned i = 0; i < nparams; i++) {
        snprintf(gm->pnames[i], sizeof(gm->pnames[0]), "%s", params[i]);
        gm->ptypes[i] = ptypes[i];
    }
    gm->ret_type = ret_type;
    SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
    gm->body_pos = body.pos;
    gm->body_line = body.line;
    gm->body_tok = body.t;
    sw_skip_block(p);
    (void)sw_accept_sym(p, ";");
}

/* S13a: parse a generic initializer inside a generic class template. The
 * initializer's own parameters are appended after the enclosing type's
 * parameters, so constructor calls can infer both groups together before
 * replaying the header against the concrete outer arguments. */
static void sw_declare_generic_init_template(SwiftParser *p, SwGenericType *gt,
                                             SwGenMethod *gm, int line) {
    if (p->generic_count == SW_MAX_GENERICS)
        cf_die(line, "swift: too many generic methods");
    int gi = p->generic_count;
    SwGeneric *g = &p->generics[gi];
    memset(g, 0, sizeof(*g));
    snprintf(g->name, sizeof(g->name), "init");
    g->line = line;
    g->owner_kind = 4;
    g->owner_index = p->generic_type_decl;
    g->method_index = -1;
    g->ntypes = gt->ntypes;
    for (int k = 0; k < gt->ntypes; k++) {
        snprintf(g->tnames[k], sizeof(g->tnames[k]), "%s", gt->tnames[k]);
        g->nconstraints[k] = gt->nconstraints[k];
        for (int c = 0; c < gt->nconstraints[k]; c++)
            g->constraints[k][c] = gt->constraints[k][c];
    }
    SwSave sig = {p->lex.pos, p->lex.line, p->lex.t};
    sw_parse_type_param_list(p, g, "init", line);
    p->generic_decl = gi;
    p->inout_allowed = 0;
    char params[16][48];
    int ptypes[16];
    unsigned nparams = 0;
    int ret_type = 0;
    (void)sw_parse_signature(p, params, ptypes, &nparams, &ret_type, line);
    sw_parse_where_clause(p, g->ntypes, g->tnames, g->nconstraints,
                          g->constraints, &g->neq, g->eq_lhs, g->eq_rhs,
                          line);
    p->generic_decl = -1;
    for (int k = gt->ntypes; k < g->ntypes; k++) {
        int used = 0;
        for (unsigned i = 0; i < nparams; i++)
            if (sw_is_param(p, ptypes[i]) && p->types[ptypes[i]].ref == k)
                used = 1;
        if (!used)
            cf_die(line, "swift: cannot infer generic type parameter '%s' for 'init'",
                   g->tnames[k]);
    }
    g->nparams = (int)nparams;
    for (unsigned i = 0; i < nparams; i++) {
        snprintf(g->pnames[i], sizeof(g->pnames[0]), "%s", params[i]);
        g->ptypes[i] = ptypes[i];
    }
    g->ret_type = ret_type;
    g->inout_mask = p->sig_inout_mask;
    SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
    g->body_pos = body.pos;
    g->body_line = body.line;
    g->body_tok = body.t;
    sw_skip_block(p);
    (void)sw_accept_sym(p, ";");
    memset(gm, 0, sizeof(*gm));
    snprintf(gm->name, sizeof(gm->name), "init");
    gm->is_generic = 1;
    gm->gen_index = gi;
    gm->nouter = gt->ntypes;
    gm->line = line;
    gm->sig_pos = sig.pos;
    gm->sig_line = sig.line;
    gm->sig_tok = sig.t;
    p->generic_count++;
}

static void sw_parse_generic_type_body(SwiftParser *p, SwGenericType *gt) {
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        if (p->lex.t.kind == SW_EOF)
            cf_die(gt->line, "swift: unterminated generic type '%s'", gt->name);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "typealias")) {
            sw_parse_typealias(p, &gt->naliases, gt->alias_names,
                               gt->alias_types, gt->line);
            continue;
        }
        if (gt->kind == 2) {
            int is_mutating = 0;
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating")) {
                is_mutating = 1;
                sw_next(&p->lex);
                if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")))
                    cf_die(p->lex.t.line,
                           "swift: expected 'func' after 'mutating' in generic enum '%s'",
                           gt->name);
            }
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")) {
                int mline = p->lex.t.line;
                sw_next(&p->lex);
                if (p->lex.t.kind != SW_ID)
                    cf_die(mline, "swift: expected a generic enum method name");
                char mname[48];
                snprintf(mname, sizeof(mname), "%s", p->lex.t.text);
                sw_next(&p->lex);
                for (int i = 0; i < gt->nmethods; i++)
                    if (!strcmp(gt->methods[i].name, mname))
                        cf_die(mline, "swift: duplicate method '%s'", mname);
                if (gt->nmethods == SW_MAX_METHODS)
                    cf_die(mline, "swift: too many methods in generic type '%s'", gt->name);
                SwGenMethod *gm = &gt->methods[gt->nmethods++];
                sw_parse_gen_method(p, gm, mname, is_mutating, mline);
                continue;
            }
            if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "case")))
                cf_die(p->lex.t.line, "swift: expected case or func in generic enum '%s'",
                       gt->name);
            sw_next(&p->lex);
            for (;;) {
                if (p->lex.t.kind != SW_ID)
                    cf_die(p->lex.t.line, "swift: expected an enum case name");
                char cname[48];
                snprintf(cname, sizeof(cname), "%s", p->lex.t.text);
                int cline = p->lex.t.line;
                sw_next(&p->lex);
                for (int i = 0; i < gt->ncases; i++)
                    if (!strcmp(gt->cases[i].name, cname))
                        cf_die(cline, "swift: duplicate enum case '%s'", cname);
                if (gt->ncases == SW_MAX_ENUM_CASES)
                    cf_die(cline, "swift: too many enum cases");
                SwGenCase *gc = &gt->cases[gt->ncases];
                memset(gc, 0, sizeof(*gc));
                gc->value = gt->ncases;
                snprintf(gc->name, sizeof(gc->name), "%s", cname);
                gt->ncases++;
                if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
                    sw_next(&p->lex);
                    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
                        if (gc->nfields == SW_MAX_FIELDS)
                            cf_die(cline, "swift: too many payload fields in '%s'", cname);
                        SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
                        char label[32] = "";
                        if (p->lex.t.kind == SW_ID) {
                            SwToken lab = p->lex.t;
                            sw_next(&p->lex);
                            if (sw_accept_sym(p, ":")) {
                                if (strcmp(lab.text, "_") != 0)
                                    snprintf(label, sizeof(label), "%s", lab.text);
                            } else {
                                p->lex.pos = save.pos;
                                p->lex.line = save.line;
                                p->lex.t = save.t;
                            }
                        }
                        int ft = sw_parse_type(p);
                        int fi = gc->nfields++;
                        snprintf(gc->field_names[fi], sizeof(gc->field_names[fi]), "%s", label);
                        gc->field_types[fi] = ft;
                        if (!sw_accept_sym(p, ",")) break;
                    }
                    sw_expect_sym(p, ")");
                }
                if (!sw_accept_sym(p, ",")) break;
            }
            (void)sw_accept_sym(p, ";");
            continue;
        }
        if (gt->kind == 3 && p->lex.t.kind == SW_ID &&
            !strcmp(p->lex.t.text, "init")) {
            int iline = p->lex.t.line;
            if (gt->has_init)
                cf_die(iline, "swift: duplicate init in generic class '%s'", gt->name);
            sw_next(&p->lex);
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
                sw_declare_generic_init_template(p, gt, &gt->init, iline);
                gt->has_init = 1;
                continue;
            }
            char params[16][48];
            int ptypes[16];
            unsigned nparams = 0;
            int ret_type = 0;
            p->inout_allowed = 0;
            (void)sw_parse_signature(p, params, ptypes, &nparams, &ret_type, iline);
            if (ret_type != 0)
                cf_die(iline, "swift: init cannot declare a return type");
            SwGenMethod *gm = &gt->init;
            memset(gm, 0, sizeof(*gm));
            snprintf(gm->name, sizeof(gm->name), "init");
            gm->line = iline;
            gm->nparams = (int)nparams;
            for (unsigned i = 0; i < nparams; i++) {
                snprintf(gm->pnames[i], sizeof(gm->pnames[0]), "%s", params[i]);
                gm->ptypes[i] = ptypes[i];
            }
            SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
            gm->body_pos = body.pos;
            gm->body_line = body.line;
            gm->body_tok = body.t;
            gt->has_init = 1;
            sw_skip_block(p);
            (void)sw_accept_sym(p, ";");
            continue;
        }
        int is_mutating = 0;
        if (gt->kind != 3 && p->lex.t.kind == SW_ID &&
            !strcmp(p->lex.t.text, "mutating")) {
            is_mutating = 1;
            sw_next(&p->lex);
            if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")))
                cf_die(p->lex.t.line,
                       "swift: expected 'func' after 'mutating' in generic type '%s'",
                       gt->name);
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")) {
            int mline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                cf_die(mline, "swift: expected a generic type method name");
            char mname[48];
            snprintf(mname, sizeof(mname), "%s", p->lex.t.text);
            sw_next(&p->lex);
            for (int i = 0; i < gt->nmethods; i++)
                if (!strcmp(gt->methods[i].name, mname))
                    cf_die(mline, "swift: duplicate method '%s'", mname);
            if (gt->nmethods == SW_MAX_METHODS)
                cf_die(mline, "swift: too many methods in generic type '%s'", gt->name);
            SwGenMethod *gm = &gt->methods[gt->nmethods++];
            sw_parse_gen_method(p, gm, mname, is_mutating, mline);
            continue;
        }
        if (p->lex.t.kind == SW_ID &&
            (!strcmp(p->lex.t.text, "var") || !strcmp(p->lex.t.text, "let"))) {
            int fline = p->lex.t.line;
            int is_let = !strcmp(p->lex.t.text, "let");
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                cf_die(fline, "swift: expected a field name");
            char fname[48];
            snprintf(fname, sizeof(fname), "%s", p->lex.t.text);
            sw_next(&p->lex);
            for (int i = 0; i < gt->nfields; i++)
                if (!strcmp(gt->fields[i].name, fname))
                    cf_die(fline, "swift: duplicate field '%s'", fname);
            if (gt->nfields == SW_MAX_FIELDS)
                cf_die(fline, "swift: too many fields in generic type '%s'", gt->name);
            sw_expect_sym(p, ":");
            int ftype = sw_parse_type(p);
            if (gt->kind == 3 && p->lex.t.kind == SW_SYM &&
                !strcmp(p->lex.t.text, "="))
                cf_die(fline,
                       "swift: class field default values are not in the subset; assign in init");
            int fi = gt->nfields++;
            snprintf(gt->fields[fi].name, sizeof(gt->fields[fi].name), "%s", fname);
            gt->fields[fi].ftype = ftype;
            gt->fields[fi].is_let = is_let;
            (void)sw_accept_sym(p, ";");
            continue;
        }
        cf_die(p->lex.t.line, "swift: expected a field, init or func in generic type '%s'",
               gt->name);
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
    if (gt->kind == 3 && gt->nfields > 0 && !gt->has_init)
        cf_die(gt->line, "swift: class '%s' requires an explicit init", gt->name);
}

static void sw_declare_generic_type(SwiftParser *p, int kind, const char *name,
                                    int line) {
    if (p->gen_type_count == SW_MAX_GEN_TYPES)
        cf_die(line, "swift: too many generic types");
    if (sw_gen_type_find(p, name))
        cf_die(line, "swift: duplicate type '%s'", name);
    int gi = p->gen_type_count;
    SwGenericType *gt = &p->gen_types[gi];
    memset(gt, 0, sizeof(*gt));
    snprintf(gt->name, sizeof(gt->name), "%s", name);
    gt->kind = kind;
    gt->line = line;
    SwGeneric tmp;
    memset(&tmp, 0, sizeof(tmp));
    sw_parse_type_param_list(p, &tmp, name, line);
    const char *kind_name = kind == 1 ? "struct" : kind == 2 ? "enum" : "class";
    if (sw_accept_sym(p, ":"))
        sw_parse_proto_list(p, gt->protos, &gt->nproto, kind_name, name, line);
    gt->ntypes = tmp.ntypes;
    for (int i = 0; i < tmp.ntypes; i++) {
        snprintf(gt->tnames[i], sizeof(gt->tnames[i]), "%s", tmp.tnames[i]);
        gt->nconstraints[i] = tmp.nconstraints[i];
        for (int k = 0; k < tmp.nconstraints[i]; k++)
            gt->constraints[i][k] = tmp.constraints[i][k];
    }
    p->gen_type_count++;
    p->generic_type_decl = gi;
    sw_parse_where_clause(p, gt->ntypes, gt->tnames, gt->nconstraints,
                          gt->constraints, &gt->neq, gt->eq_lhs, gt->eq_rhs,
                          line);
    sw_parse_generic_type_body(p, gt);
    p->generic_type_decl = -1;
}

static int sw_subst_protocol_type(SwiftParser *p, int t, int naliases,
                                  char alias_names[SW_MAX_TYPEALIASES][48],
                                  int *alias_types, int line) {
    if (t < 0) return t;
    if (p->types[t].kind == SW_T_OPTIONAL) {
        int inner = sw_subst_protocol_type(p, p->types[t].inner, naliases,
                                           alias_names, alias_types, line);
        return sw_type_intern(p, SW_T_OPTIONAL, 0, inner);
    }
    if (p->types[t].kind == SW_T_ASSOC) {
        int proto = p->types[t].ref;
        int ai = p->types[t].inner;
        if (proto < 0 || proto >= p->protocol_count)
            cf_die(line, "swift: internal: bad associated type reference");
        const char *aname = p->protocols[proto].assoc_names[ai];
        for (int i = 0; i < naliases; i++)
            if (!strcmp(alias_names[i], aname)) return alias_types[i];
        cf_die(line, "swift: missing implementation of associated type '%s'", aname);
    }
    return t;
}

static int sw_assoc_pattern_candidate(SwiftParser *p, int pat, int proto,
                                      int ai, int actual, int *out) {
    if (pat < 0) return 0;
    SwType *pt = &p->types[pat];
    if (pt->kind == SW_T_ASSOC) {
        if (pt->ref == proto && pt->inner == ai) {
            *out = actual;
            return 1;
        }
        return 0;
    }
    if (pt->kind == SW_T_OPTIONAL && actual >= 0 &&
        p->types[actual].kind == SW_T_OPTIONAL)
        return sw_assoc_pattern_candidate(p, pt->inner, proto, ai,
                                          p->types[actual].inner, out);
    return 0;
}

/* S11b: infer missing associatedtype aliases for a conformer from protocol
 * property and method requirement signatures before conformance validation. */
static void sw_infer_conformer_associatives(SwiftParser *p, const char *kind,
                                            const char *name, SwFunc *methods,
                                            int nmethods, SwField *fields,
                                            int nfields, int *protos,
                                            int nproto, int *naliases,
                                            char alias_names[SW_MAX_TYPEALIASES][48],
                                            int *alias_types, int line) {
    for (int pi = 0; pi < nproto; pi++) {
        int proto = protos[pi];
        SwProtocol *pr = &p->protocols[proto];
        for (int ai = 0; ai < pr->nassocs; ai++) {
            const char *aname = pr->assoc_names[ai];
            int have = 0;
            for (int k = 0; k < *naliases; k++)
                if (!strcmp(alias_names[k], aname)) { have = 1; break; }
            if (have) continue;
            int inferred = -1;
            for (int ri = 0; ri < pr->nmethods; ri++) {
                SwFunc *req = &pr->methods[ri];
                if (req->is_generic) continue;
                int mi = sw_methods_find(methods, nmethods, req->name);
                if (mi < 0) continue;
                SwFunc *got = &methods[mi];
                if (got->is_generic) continue;
                for (int k = 0; k < req->nparams; k++) {
                    int cand;
                    if (sw_assoc_pattern_candidate(p, req->ptypes[k], proto,
                                                   ai, got->ptypes[k], &cand)) {
                        if (inferred >= 0 && inferred != cand)
                            cf_die(line,
                                   "swift: associated type '%s' is inferred inconsistently for %s '%s'",
                                   aname, kind, name);
                        inferred = cand;
                    }
                }
                int cand;
                if (sw_assoc_pattern_candidate(p, req->ret_type, proto, ai,
                                               got->ret_type, &cand)) {
                    if (inferred >= 0 && inferred != cand)
                        cf_die(line,
                               "swift: associated type '%s' is inferred inconsistently for %s '%s'",
                               aname, kind, name);
                    inferred = cand;
                }
            }
            for (int ri = 0; ri < pr->nprops; ri++) {
                SwProtoProp *req = &pr->props[ri];
                int fi = -1;
                for (int k = 0; k < nfields; k++)
                    if (!strcmp(fields[k].name, req->name)) { fi = k; break; }
                if (fi < 0) continue;
                int cand;
                if (sw_assoc_pattern_candidate(p, req->type, proto, ai,
                                               fields[fi].type, &cand)) {
                    if (inferred >= 0 && inferred != cand)
                        cf_die(line,
                               "swift: associated type '%s' is inferred inconsistently for %s '%s'",
                               aname, kind, name);
                    inferred = cand;
                }
            }
            if (inferred >= 0) {
                if (*naliases == SW_MAX_TYPEALIASES)
                    cf_die(line, "swift: too many typealiases");
                snprintf(alias_names[*naliases], sizeof(alias_names[0]), "%s",
                         aname);
                alias_types[*naliases] = inferred;
                (*naliases)++;
            }
        }
    }
}

static int sw_generic_constraints_equal(const SwGeneric *a, const SwGeneric *b,
                                        int k) {
    if (a->nconstraints[k] != b->nconstraints[k]) return 0;
    for (int i = 0; i < a->nconstraints[k]; i++) {
        int found = 0;
        for (int j = 0; j < b->nconstraints[k]; j++)
            if (a->constraints[k][i] == b->constraints[k][j]) found = 1;
        if (!found) return 0;
    }
    return 1;
}

/* S13b: compare a protocol extension default's generic signature directly
 * with the generic requirement template. */
static int sw_generic_templates_equal(const SwGeneric *a, const SwGeneric *b) {
    if (a->ntypes != b->ntypes || a->nparams != b->nparams ||
        a->ret_type != b->ret_type || a->inout_mask != b->inout_mask)
        return 0;
    for (int k = 0; k < a->nparams; k++)
        if (a->ptypes[k] != b->ptypes[k]) return 0;
    for (int k = 0; k < a->ntypes; k++)
        if (!sw_generic_constraints_equal(a, b, k)) return 0;
    if (a->neq != b->neq) return 0;
    for (int i = 0; i < a->neq; i++)
        if (a->eq_lhs[i] != b->eq_lhs[i] || a->eq_rhs[i] != b->eq_rhs[i])
            return 0;
    return 1;
}

/* S13b: check that a conformer's generic method matches a generic protocol
 * requirement after substituting the protocol's associated-type aliases. */
static int sw_generic_requirement_matches(SwiftParser *p, const SwGeneric *req,
                                          const SwGeneric *got, int naliases,
                                          char alias_names[SW_MAX_TYPEALIASES][48],
                                          int *alias_types, int line) {
    if (req->ntypes != got->ntypes || req->nparams != got->nparams ||
        req->inout_mask != got->inout_mask)
        return 0;
    int rret = sw_subst_protocol_type(p, req->ret_type, naliases, alias_names,
                                      alias_types, line);
    if (got->ret_type != rret) return 0;
    for (int k = 0; k < req->nparams; k++) {
        int rpt = sw_subst_protocol_type(p, req->ptypes[k], naliases,
                                         alias_names, alias_types, line);
        if (got->ptypes[k] != rpt) return 0;
    }
    for (int k = 0; k < req->ntypes; k++)
        if (!sw_generic_constraints_equal(req, got, k)) return 0;
    if (req->neq != got->neq) return 0;
    for (int i = 0; i < req->neq; i++) {
        int rl = sw_subst_protocol_type(p, req->eq_lhs[i], naliases,
                                        alias_names, alias_types, line);
        int rr = sw_subst_protocol_type(p, req->eq_rhs[i], naliases,
                                        alias_names, alias_types, line);
        if (got->eq_lhs[i] != rl || got->eq_rhs[i] != rr) return 0;
    }
    return 1;
}

static void sw_validate_conformance(SwiftParser *p, const char *kind,
                                    const char *name, SwFunc *methods, int nmethods,
                                    int *protos, int nproto, int naliases,
                                    char alias_names[SW_MAX_TYPEALIASES][48],
                                    int *alias_types, int line) {
    for (int pi = 0; pi < nproto; pi++) {
        SwProtocol *pr = &p->protocols[protos[pi]];
        for (int ai = 0; ai < pr->nassocs; ai++) {
            int found = -1;
            for (int k = 0; k < naliases; k++)
                if (!strcmp(alias_names[k], pr->assoc_names[ai])) { found = k; break; }
            if (found < 0)
                cf_die(line,
                       "swift: %s '%s' does not implement protocol '%s' associated type '%s'",
                       kind, name, pr->name, pr->assoc_names[ai]);
            if (pr->assoc_proto[ai] >= 0 &&
                !sw_type_conforms(p, alias_types[found], pr->assoc_proto[ai]))
                cf_die(line,
                       "swift: %s '%s' associated type '%s' does not conform to protocol '%s'",
                       kind, name, pr->assoc_names[ai],
                       p->protocols[pr->assoc_proto[ai]].name);
        }
        for (int ri = 0; ri < pr->nmethods; ri++) {
            SwFunc *req = &pr->methods[ri];
            int mi = sw_methods_find(methods, nmethods, req->name);
            if (mi < 0) {
                if (req->has_default) continue;
                cf_die(line, "swift: %s '%s' does not implement protocol '%s' method '%s'",
                       kind, name, pr->name, req->name);
            }
            SwFunc *got = &methods[mi];
            if (req->is_generic) {
                if (!got->is_generic || !sw_generic_requirement_matches(
                        p, &p->generics[req->gen_index],
                        &p->generics[got->gen_index], naliases, alias_names,
                        alias_types, line))
                    cf_die(line,
                           "swift: %s '%s' method '%s' does not match protocol '%s'",
                           kind, name, req->name, pr->name);
                if (strcmp(kind, "class") != 0 &&
                    got->is_mutating != req->is_mutating)
                    cf_die(line,
                           "swift: %s '%s' method '%s' does not match protocol '%s' mutating requirement",
                           kind, name, req->name, pr->name);
                continue;
            }
            int req_ptypes[16];
            int req_flat = 0;
            for (int k = 0; k < req->nparams; k++) {
                req_ptypes[k] = sw_subst_protocol_type(p, req->ptypes[k],
                                                       naliases, alias_names,
                                                       alias_types, line);
                req_flat += sw_type_nvals(p, req_ptypes[k]);
            }
            int req_ret = sw_subst_protocol_type(p, req->ret_type, naliases,
                                                 alias_names, alias_types, line);
            bool ok = got->nparams == req->nparams &&
                      got->ret_type == req_ret &&
                      got->flat_arity == req_flat;
            for (int k = 0; ok && k < req->nparams; k++)
                if (got->ptypes[k] != req_ptypes[k]) ok = false;
            if (!ok)
                cf_die(line, "swift: %s '%s' method '%s' does not match protocol '%s'",
                       kind, name, req->name, pr->name);
            if (strcmp(kind, "class") != 0 && got->is_mutating != req->is_mutating)
                cf_die(line,
                       "swift: %s '%s' method '%s' does not match protocol '%s' mutating requirement",
                       kind, name, req->name, pr->name);
        }
    }
}

static void sw_validate_properties(SwiftParser *p, const char *kind, const char *name,
                                   SwField *fields, int nfields,
                                   int *protos, int nproto, int naliases,
                                   char alias_names[SW_MAX_TYPEALIASES][48],
                                   int *alias_types, int line) {
    for (int pi = 0; pi < nproto; pi++) {
        SwProtocol *pr = &p->protocols[protos[pi]];
        for (int ri = 0; ri < pr->nprops; ri++) {
            SwProtoProp *req = &pr->props[ri];
            int fi = -1;
            for (int k = 0; k < nfields; k++)
                if (!strcmp(fields[k].name, req->name)) { fi = k; break; }
            if (fi < 0)
                cf_die(line,
                       "swift: %s '%s' does not implement protocol '%s' property '%s'",
                       kind, name, pr->name, req->name);
            int req_type = sw_subst_protocol_type(p, req->type, naliases,
                                                  alias_names, alias_types, line);
            if (fields[fi].type != req_type)
                cf_die(line,
                       "swift: %s '%s' property '%s' does not match protocol '%s' type",
                       kind, name, req->name, pr->name);
            if (req->is_settable && fields[fi].is_let)
                cf_die(line,
                       "swift: %s '%s' property '%s' is read-only but protocol '%s' requires get set",
                       kind, name, req->name, pr->name);
        }
    }
}

static void sw_validate_all_conformers(SwiftParser *p) {
    for (int i = 0; i < p->enum_count; i++) {
        SwEnum *en = &p->enums[i];
        sw_infer_conformer_associatives(p, "enum", en->name, en->methods,
                                        en->nmethods, NULL, 0, en->protos,
                                        en->nproto, &en->naliases,
                                        en->alias_names, en->alias_types, 0);
        sw_validate_conformance(p, "enum", en->name, en->methods, en->nmethods,
                                en->protos, en->nproto, en->naliases,
                                en->alias_names, en->alias_types, 0);
        sw_validate_properties(p, "enum", en->name, NULL, 0,
                               en->protos, en->nproto, en->naliases,
                               en->alias_names, en->alias_types, 0);
    }
    for (int i = 0; i < p->struct_count; i++) {
        SwStruct *sd = &p->structs[i];
        if (sd->is_tuple) continue;
        sw_infer_conformer_associatives(p, "struct", sd->name, sd->methods,
                                        sd->nmethods, sd->fields, sd->nfields,
                                        sd->protos, sd->nproto, &sd->naliases,
                                        sd->alias_names, sd->alias_types, 0);
        sw_validate_conformance(p, "struct", sd->name, sd->methods, sd->nmethods,
                                sd->protos, sd->nproto, sd->naliases,
                                sd->alias_names, sd->alias_types, 0);
        sw_validate_properties(p, "struct", sd->name, sd->fields, sd->nfields,
                               sd->protos, sd->nproto, sd->naliases,
                               sd->alias_names, sd->alias_types, 0);
    }
    for (int i = 0; i < p->class_count; i++) {
        SwClass *cd = &p->classes[i];
        sw_infer_conformer_associatives(p, "class", cd->name, cd->methods,
                                        cd->nmethods, cd->fields, cd->nfields,
                                        cd->protos, cd->nproto, &cd->naliases,
                                        cd->alias_names, cd->alias_types, 0);
        sw_validate_conformance(p, "class", cd->name, cd->methods, cd->nmethods,
                                cd->protos, cd->nproto, cd->naliases,
                                cd->alias_names, cd->alias_types, 0);
        sw_validate_properties(p, "class", cd->name, cd->fields, cd->nfields,
                               cd->protos, cd->nproto, cd->naliases,
                               cd->alias_names, cd->alias_types, 0);
    }
}

static void sw_enum_def(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* enum */
    if (p->lex.t.kind != SW_ID) cf_die(line, "swift: expected an enum name");
    char ename[48];
    snprintf(ename, sizeof(ename), "%s", p->lex.t.text);
    if (sw_enum_find(p, ename) || sw_struct_find(p, ename) ||
        sw_class_find(p, ename) || sw_protocol_find(p, ename) ||
        sw_actor_find(p, ename) || sw_gen_type_find(p, ename))
        cf_die(line, "swift: duplicate type '%s'", ename);
    sw_next(&p->lex);
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
        sw_declare_generic_type(p, 2, ename, line);
        return;
    }
    if (p->enum_count == SW_MAX_ENUMS) cf_die(line, "swift: too many enums");
    SwEnum *en = &p->enums[p->enum_count];
    memset(en, 0, sizeof(*en));
    snprintf(en->name, sizeof(en->name), "%s", ename);
    en->type_id = sw_type_intern(p, SW_T_ENUM, p->enum_count, 0);
    p->enum_count++;
    if (sw_accept_sym(p, ":"))
        sw_parse_proto_list(p, en->protos, &en->nproto, "enum", en->name, line);
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        if (p->lex.t.kind == SW_EOF)
            cf_die(line, "swift: unterminated enum '%s'", en->name);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "typealias")) {
            sw_parse_typealias(p, &en->naliases, en->alias_names,
                               en->alias_types, line);
            continue;
        }
        int is_mutating = 0;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating")) {
            is_mutating = 1;
            sw_next(&p->lex);
            if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")))
                cf_die(p->lex.t.line, "swift: expected 'func' after 'mutating' in enum '%s'", en->name);
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")) {
            int mline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                cf_die(mline, "swift: expected an enum method name");
            char mname[48];
            snprintf(mname, sizeof(mname), "%s", p->lex.t.text);
            sw_next(&p->lex);
            if (sw_enum_method_index(en, mname) >= 0)
                cf_die(mline, "swift: duplicate method '%s'", mname);
            if (en->nmethods == SW_MAX_METHODS)
                cf_die(mline, "swift: too many methods in enum '%s'", en->name);
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
                SwFunc *m = &en->methods[en->nmethods++];
                sw_declare_generic_method(p, m, mname, 2, (int)(en - p->enums),
                                          en->nmethods - 1, is_mutating, mline);
                continue;
            }
            char params[16][48];
            int ptypes[16];
            unsigned nparams = 0;
            int ret_type = 0;
            int flat = sw_parse_signature(p, params, ptypes, &nparams, &ret_type, mline);
            SwFunc *m = &en->methods[en->nmethods++];
            sw_store_callable(m, mname, g_cf.core_count++, params, ptypes,
                              nparams, ret_type, flat);
            m->is_mutating = is_mutating;
            sw_skip_block(p);
            (void)sw_accept_sym(p, ";");
            continue;
        }
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "case"))
            cf_die(p->lex.t.line, "swift: expected 'case' or 'func' in enum");
        sw_next(&p->lex);
        for (;;) {
            if (p->lex.t.kind != SW_ID)
                cf_die(p->lex.t.line, "swift: expected an enum case name");
            char cname[48];
            snprintf(cname, sizeof(cname), "%s", p->lex.t.text);
            int cline = p->lex.t.line;
            sw_next(&p->lex);
            if (en->ncases == SW_MAX_ENUM_CASES)
                cf_die(cline, "swift: too many enum cases");
            for (int i = 0; i < en->ncases; i++)
                if (!strcmp(en->cases[i].name, cname))
                    cf_die(cline, "swift: duplicate enum case '%s'", cname);
            SwEnumCase *ec = &en->cases[en->ncases];
            memset(ec, 0, sizeof(*ec));
            ec->value = en->ncases;
            snprintf(ec->name, sizeof(ec->name), "%s", cname);
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
                sw_next(&p->lex);
                while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
                    if (ec->nfields == SW_MAX_FIELDS)
                        cf_die(cline, "swift: too many payload fields in '%s'", cname);
                    SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
                    char label[32] = "";
                    if (p->lex.t.kind == SW_ID) {
                        SwToken lab = p->lex.t;
                        sw_next(&p->lex);
                        if (sw_accept_sym(p, ":")) {
                            if (strcmp(lab.text, "_") != 0)
                                snprintf(label, sizeof(label), "%s", lab.text);
                        } else {
                            p->lex.pos = save.pos;
                            p->lex.line = save.line;
                            p->lex.t = save.t;
                        }
                    }
                    int ft = sw_parse_type(p);
                    int fi = ec->nfields++;
                    snprintf(ec->field_names[fi], sizeof(ec->field_names[fi]), "%s", label);
                    ec->field_types[fi] = ft;
                    ec->field_off[fi] = ec->total_nvals;
                    ec->total_nvals += sw_type_nvals(p, ft);
                    if (ec->total_nvals > SW_MAX_WIRES - 1)
                        cf_die(cline, "swift: enum payload exceeds the wire limit");
                    if (!sw_accept_sym(p, ",")) break;
                }
                sw_expect_sym(p, ")");
                if (ec->nfields > 0) {
                    en->has_payload = 1;
                    if (ec->total_nvals > en->payload_nvals)
                        en->payload_nvals = ec->total_nvals;
                }
            }
            en->ncases++;
            if (!sw_accept_sym(p, ",")) break;
        }
        (void)sw_accept_sym(p, ";");
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
}

static void sw_struct_def(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* struct */
    if (p->lex.t.kind != SW_ID) cf_die(line, "swift: expected a struct name");
    char sname[48];
    snprintf(sname, sizeof(sname), "%s", p->lex.t.text);
    if (sw_struct_find(p, sname) || sw_enum_find(p, sname) ||
        sw_class_find(p, sname) || sw_protocol_find(p, sname) ||
        sw_actor_find(p, sname) || sw_gen_type_find(p, sname))
        cf_die(line, "swift: duplicate type '%s'", sname);
    sw_next(&p->lex);
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
        sw_declare_generic_type(p, 1, sname, line);
        return;
    }
    if (p->struct_count == SW_MAX_STRUCTS) cf_die(line, "swift: too many structs");
    int idx = p->struct_count;
    SwStruct *sd = &p->structs[idx];
    memset(sd, 0, sizeof(*sd));
    snprintf(sd->name, sizeof(sd->name), "%s", sname);
    sd->type_id = sw_type_intern(p, SW_T_STRUCT, idx, 0);
    p->struct_count++;
    if (sw_accept_sym(p, ":"))
        sw_parse_proto_list(p, sd->protos, &sd->nproto, "struct", sd->name, line);
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        if (p->lex.t.kind == SW_EOF)
            cf_die(line, "swift: unterminated struct '%s'", sd->name);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "typealias")) {
            sw_parse_typealias(p, &sd->naliases, sd->alias_names,
                               sd->alias_types, line);
            continue;
        }
        int is_mutating = 0;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating")) {
            is_mutating = 1;
            sw_next(&p->lex);
            if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")))
                cf_die(p->lex.t.line, "swift: expected 'func' after 'mutating' in struct '%s'", sd->name);
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")) {
            int mline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                cf_die(mline, "swift: expected a struct method name");
            char mname[48];
            snprintf(mname, sizeof(mname), "%s", p->lex.t.text);
            sw_next(&p->lex);
            if (sw_struct_method_index(sd, mname) >= 0)
                cf_die(mline, "swift: duplicate method '%s'", mname);
            if (sd->nmethods == SW_MAX_METHODS)
                cf_die(mline, "swift: too many methods in struct '%s'", sd->name);
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
                SwFunc *m = &sd->methods[sd->nmethods++];
                sw_declare_generic_method(p, m, mname, 1, (int)(sd - p->structs),
                                          sd->nmethods - 1, is_mutating, mline);
                continue;
            }
            char params[16][48];
            int ptypes[16];
            unsigned nparams = 0;
            int ret_type = 0;
            int flat = sw_parse_signature(p, params, ptypes, &nparams, &ret_type, mline);
            int self_n = sw_type_nvals(p, sd->type_id);
            if (self_n + flat > MAX_CALL_ARGS)
                cf_die(mline, "swift: too many flattened parameters in method '%s'", mname);
            SwFunc *m = &sd->methods[sd->nmethods++];
            sw_store_callable(m, mname, g_cf.core_count++, params, ptypes,
                              nparams, ret_type, flat);
            m->is_mutating = is_mutating;
            sw_skip_block(p);
            (void)sw_accept_sym(p, ";");
            continue;
        }
        if (p->lex.t.kind != SW_ID ||
            (strcmp(p->lex.t.text, "var") && strcmp(p->lex.t.text, "let")))
            cf_die(p->lex.t.line, "swift: expected 'var', 'let' or 'func' in struct");
        int is_let = !strcmp(p->lex.t.text, "let");
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID) cf_die(p->lex.t.line, "swift: expected a field name");
        if (sd->nfields == SW_MAX_FIELDS)
            cf_die(p->lex.t.line, "swift: too many fields in struct '%s'", sd->name);
        char fname[48];
        snprintf(fname, sizeof(fname), "%s", p->lex.t.text);
        sw_next(&p->lex);
        sw_expect_sym(p, ":");
        int ftype = sw_parse_type(p);
        for (int i = 0; i < sd->nfields; i++)
            if (!strcmp(sd->fields[i].name, fname))
                cf_die(p->lex.t.line, "swift: duplicate field '%s'", fname);
        snprintf(sd->fields[sd->nfields].name, sizeof(sd->fields[0].name), "%s", fname);
        sd->fields[sd->nfields].type = ftype;
        sd->fields[sd->nfields].is_let = is_let;
        sd->field_off[sd->nfields] = sd->total_nvals;
        sd->total_nvals += sw_type_nvals(p, ftype);
        if (sd->total_nvals > SW_MAX_WIRES)
            cf_die(p->lex.t.line, "swift: struct exceeds the flattened wire limit");
        sd->nfields++;
        (void)sw_accept_sym(p, ";");
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
}

static void sw_skip_block(SwiftParser *p) {
    if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")))
        cf_die(p->lex.t.line, "swift: expected '{'");
    int depth = 0;
    while (p->lex.t.kind != SW_EOF) {
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")) {
            depth++;
        } else if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}")) {
            depth--;
            sw_next(&p->lex);
            if (depth == 0) return;
            continue;
        }
        sw_next(&p->lex);
    }
    cf_die(p->lex.t.line, "swift: unterminated block");
}

static void sw_skip_definition(SwiftParser *p) {
    sw_next(&p->lex);                       /* keyword */
    if (p->lex.t.kind == SW_ID) sw_next(&p->lex);
    while (p->lex.t.kind != SW_EOF &&
           !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")))
        sw_next(&p->lex);
    if (p->lex.t.kind == SW_EOF)
        cf_die(p->lex.t.line, "swift: unterminated definition");
    sw_skip_block(p);
    (void)sw_accept_sym(p, ";");
}

static int sw_current_def_is_generic_type(SwiftParser *p) {
    SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
    sw_next(&p->lex);
    int is_generic = 0;
    if (p->lex.t.kind == SW_ID) {
        char name[64];
        snprintf(name, sizeof(name), "%s", p->lex.t.text);
        sw_next(&p->lex);
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<") &&
            sw_gen_type_find(p, name))
            is_generic = 1;
    }
    p->lex.pos = save.pos;
    p->lex.line = save.line;
    p->lex.t = save.t;
    return is_generic;
}

static void sw_parse_generic_skip(SwiftParser *p) {
    while (p->lex.t.kind != SW_EOF &&
           !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")))
        sw_next(&p->lex);
    if (p->lex.t.kind == SW_EOF)
        cf_die(p->lex.t.line, "swift: unterminated definition");
    sw_skip_block(p);
    (void)sw_accept_sym(p, ";");
}

static int sw_parse_signature(SwiftParser *p, char params[16][48], int ptypes[16],
                              unsigned *out_nparams, int *out_ret, int line) {
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<"))
        cf_die(p->lex.t.line,
               "swift: generic methods are only supported on concrete structs, enums and classes in the S8b subset");
    unsigned nparams = 0;
    unsigned inout_mask = 0;
    p->sig_inout_mask = 0;
    sw_expect_sym(p, "(");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
        if (p->lex.t.kind != SW_ID && !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "_")))
            cf_die(p->lex.t.line, "swift: expected a parameter name");
        SwToken first = p->lex.t;
        sw_next(&p->lex);
        SwToken pname = first;
        if (!strcmp(first.text, "_") || p->lex.t.kind == SW_ID) {
            if (p->lex.t.kind != SW_ID) cf_die(p->lex.t.line, "swift: expected a parameter name");
            pname = p->lex.t;
            sw_next(&p->lex);
        }
        sw_expect_sym(p, ":");
        int is_inout = 0;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "inout")) {
            int iline = p->lex.t.line;
            is_inout = 1;
            sw_next(&p->lex);
            if (!p->inout_allowed)
                cf_die(iline, "swift: 'inout' parameters are only supported on free "
                       "functions in the S6d subset");
        }
        if (nparams == 16) cf_die(line, "swift: too many parameters");
        snprintf(params[nparams], sizeof(params[0]), "%s", pname.text);
        ptypes[nparams] = sw_parse_type(p);
        if (is_inout) {
            if (p->generic_decl >= 0 && sw_is_param(p, ptypes[nparams]))
                cf_die(line, "swift: inout generic type parameters are not in the S8a subset");
            if (!sw_is_array(p, ptypes[nparams]))
                cf_die(line, "swift: only 'inout [Int]' parameters are supported in "
                       "the S6d subset");
            inout_mask |= 1u << nparams;
        }
        nparams++;
        if (!sw_accept_sym(p, ",")) break;
    }
    sw_expect_sym(p, ")");
    int ret_type = 0;
    if (sw_accept_sym(p, "->")) ret_type = sw_parse_type(p);
    int flat = 0;
    if (p->generic_decl < 0 && p->generic_type_decl < 0) {
        for (unsigned i = 0; i < nparams; i++)
            flat += sw_type_nvals(p, ptypes[i]);
        if (flat > MAX_CALL_ARGS) cf_die(line, "swift: too many flattened parameters");
    }
    *out_nparams = nparams;
    *out_ret = ret_type;
    p->sig_inout_mask = inout_mask;
    return flat;
}

static void sw_store_callable(SwFunc *f, const char *name, unsigned core,
                              char params[16][48], int ptypes[16],
                              unsigned nparams, int ret_type, int flat) {
    memset(f, 0, sizeof(*f));
    snprintf(f->name, sizeof(f->name), "%s", name);
    f->core = core;
    f->nparams = (int)nparams;
    for (unsigned i = 0; i < nparams; i++) {
        snprintf(f->pnames[i], sizeof(f->pnames[0]), "%s", params[i]);
        f->ptypes[i] = ptypes[i];
    }
    f->ret_type = ret_type;
    f->flat_arity = flat;
}

/* S13b: parse a generic protocol requirement (`func name<T...>(...) -> R`).
 * The requirement keeps a SwGeneric signature pattern for argument inference;
 * conforming implementations supply the instantiated bodies. */
static void sw_declare_generic_protocol_requirement(
        SwiftParser *p, SwProtocol *pr, SwFunc *req, const char *mname,
        int method_index, int is_mutating, int line) {
    if (p->generic_count == SW_MAX_GENERICS)
        cf_die(line, "swift: too many generic methods");
    int gi = p->generic_count;
    SwGeneric *g = &p->generics[gi];
    memset(g, 0, sizeof(*g));
    snprintf(g->name, sizeof(g->name), "%s", mname);
    g->line = line;
    g->owner_kind = 5;
    g->owner_index = (int)(pr - p->protocols);
    g->method_index = method_index;
    g->is_mutating = is_mutating;
    sw_parse_type_param_list(p, g, mname, line);
    p->generic_decl = gi;
    p->inout_allowed = 0;
    char params[16][48];
    int ptypes[16];
    unsigned nparams = 0;
    int ret_type = 0;
    (void)sw_parse_signature(p, params, ptypes, &nparams, &ret_type, line);
    sw_parse_where_clause(p, g->ntypes, g->tnames, g->nconstraints,
                          g->constraints, &g->neq, g->eq_lhs, g->eq_rhs,
                          line);
    p->generic_decl = -1;
    for (int k = 0; k < g->ntypes; k++) {
        int used = 0;
        for (unsigned i = 0; i < nparams; i++)
            if (sw_is_param(p, ptypes[i]) && p->types[ptypes[i]].ref == k)
                used = 1;
        if (!used)
            cf_die(line, "swift: cannot infer generic type parameter '%s' for '%s'",
                   g->tnames[k], mname);
    }
    g->nparams = (int)nparams;
    for (unsigned i = 0; i < nparams; i++) {
        snprintf(g->pnames[i], sizeof(g->pnames[0]), "%s", params[i]);
        g->ptypes[i] = ptypes[i];
    }
    g->ret_type = ret_type;
    g->inout_mask = p->sig_inout_mask;
    sw_store_callable(req, mname, 0, params, ptypes, nparams, ret_type, 0);
    req->is_generic = 1;
    req->gen_index = gi;
    req->is_mutating = is_mutating;
    req->inout_mask = g->inout_mask;
    p->generic_count++;
}

/* S13b: parse the generic header of a protocol extension default and verify
 * that it matches the generic requirement template. */
static int sw_parse_generic_protocol_default(SwiftParser *p, SwProtocol *pr,
                                             SwFunc *req, const char *mname,
                                             int line) {
    if (p->generic_count == SW_MAX_GENERICS)
        cf_die(line, "swift: too many generic methods");
    int gi = p->generic_count;
    SwGeneric *g = &p->generics[gi];
    memset(g, 0, sizeof(*g));
    snprintf(g->name, sizeof(g->name), "%s", mname);
    g->line = line;
    g->owner_kind = 6;
    g->owner_index = (int)(pr - p->protocols);
    g->method_index = req->gen_index;
    g->is_mutating = req->is_mutating;
    sw_parse_type_param_list(p, g, mname, line);
    int saved_pd = p->protocol_decl;
    p->protocol_decl = (int)(pr - p->protocols);
    p->generic_decl = gi;
    p->inout_allowed = 0;
    char params[16][48];
    int ptypes[16];
    unsigned nparams = 0;
    int ret_type = 0;
    (void)sw_parse_signature(p, params, ptypes, &nparams, &ret_type, line);
    sw_parse_where_clause(p, g->ntypes, g->tnames, g->nconstraints,
                          g->constraints, &g->neq, g->eq_lhs, g->eq_rhs,
                          line);
    p->generic_decl = -1;
    p->protocol_decl = saved_pd;
    for (int k = 0; k < g->ntypes; k++) {
        int used = 0;
        for (unsigned i = 0; i < nparams; i++)
            if (sw_is_param(p, ptypes[i]) && p->types[ptypes[i]].ref == k)
                used = 1;
        if (!used)
            cf_die(line, "swift: cannot infer generic type parameter '%s' for '%s'",
                   g->tnames[k], mname);
    }
    g->nparams = (int)nparams;
    for (unsigned i = 0; i < nparams; i++) {
        snprintf(g->pnames[i], sizeof(g->pnames[0]), "%s", params[i]);
        g->ptypes[i] = ptypes[i];
    }
    g->ret_type = ret_type;
    g->inout_mask = p->sig_inout_mask;
    if (!req->is_generic ||
        !sw_generic_templates_equal(&p->generics[req->gen_index], g))
        cf_die(line, "swift: default method '%s.%s' does not match the requirement",
               pr->name, mname);
    req->has_default = 1;
    req->default_gen_index = gi;
    p->generic_count++;
    return gi;
}

static void sw_protocol_def(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* protocol */
    if (p->lex.t.kind != SW_ID) cf_die(line, "swift: expected a protocol name");
    if (p->protocol_count == SW_MAX_PROTOCOLS) cf_die(line, "swift: too many protocols");
    char pname[48];
    snprintf(pname, sizeof(pname), "%s", p->lex.t.text);
    if (sw_protocol_find(p, pname) || sw_struct_find(p, pname) ||
        sw_enum_find(p, pname) || sw_class_find(p, pname) ||
        sw_actor_find(p, pname))
        cf_die(line, "swift: duplicate type '%s'", pname);
    int idx = p->protocol_count;
    SwProtocol *pr = &p->protocols[idx];
    memset(pr, 0, sizeof(*pr));
    snprintf(pr->name, sizeof(pr->name), "%s", pname);
    pr->type_id = sw_type_intern(p, SW_T_PROTOCOL, idx, 0);
    p->protocol_count++;
    sw_next(&p->lex);
    sw_reject_generic_suffix(p, "types", p->lex.t.line);
    sw_expect_sym(p, "{");
    int saved_protocol_decl = p->protocol_decl;
    p->protocol_decl = idx;
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        if (p->lex.t.kind == SW_EOF)
            cf_die(line, "swift: unterminated protocol '%s'", pr->name);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "associatedtype")) {
            int aline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                cf_die(aline, "swift: expected an associated type name");
            char aname[48];
            snprintf(aname, sizeof(aname), "%s", p->lex.t.text);
            sw_next(&p->lex);
            for (int i = 0; i < pr->nassocs; i++)
                if (!strcmp(pr->assoc_names[i], aname))
                    cf_die(aline, "swift: duplicate associated type '%s'", aname);
            if (pr->nassocs == SW_MAX_ASSOCS)
                cf_die(aline, "swift: too many associated types in protocol '%s'",
                       pr->name);
            int ai = pr->nassocs++;
            snprintf(pr->assoc_names[ai], sizeof(pr->assoc_names[ai]), "%s", aname);
            pr->assoc_proto[ai] = -1;
            if (sw_accept_sym(p, ":")) {
                if (p->lex.t.kind != SW_ID)
                    cf_die(p->lex.t.line,
                           "swift: expected a protocol name in associatedtype constraint");
                char pn[48];
                int pline = p->lex.t.line;
                snprintf(pn, sizeof(pn), "%s", p->lex.t.text);
                sw_next(&p->lex);
                SwProtocol *apr = sw_protocol_find(p, pn);
                if (!apr)
                    cf_die(pline, "swift: unknown protocol '%s' in associatedtype constraint", pn);
                pr->assoc_proto[ai] = (int)(apr - p->protocols);
                if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "&"))
                    cf_die(p->lex.t.line,
                           "swift: multiple constraints on associatedtype are not in the S8d subset");
            }
            (void)sw_accept_sym(p, ";");
            continue;
        }
        int is_mutating = 0;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating")) {
            is_mutating = 1;
            sw_next(&p->lex);
            if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")))
                cf_die(p->lex.t.line, "swift: expected 'func' after 'mutating' in protocol '%s'",
                       pr->name);
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")) {
            int mline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                cf_die(mline, "swift: expected a protocol method name");
            char mname[48];
            snprintf(mname, sizeof(mname), "%s", p->lex.t.text);
            sw_next(&p->lex);
            if (sw_protocol_method_index(pr, mname) >= 0)
                cf_die(mline, "swift: duplicate protocol method '%s'", mname);
            if (pr->nmethods == SW_MAX_PROTO_METHODS)
                cf_die(mline, "swift: too many methods in protocol '%s'", pr->name);
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
                SwFunc *m = &pr->methods[pr->nmethods];
                sw_declare_generic_protocol_requirement(p, pr, m, mname,
                                                        pr->nmethods, is_mutating,
                                                        mline);
                pr->nmethods++;
                (void)sw_accept_sym(p, ";");
                continue;
            }
            char params[16][48];
            int ptypes[16];
            unsigned nparams = 0;
            int ret_type = 0;
            int flat = sw_parse_signature(p, params, ptypes, &nparams, &ret_type, mline);
            SwFunc *m = &pr->methods[pr->nmethods++];
            sw_store_callable(m, mname, 0, params, ptypes, nparams, ret_type, flat);
            m->is_mutating = is_mutating;
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "var")) {
            int pline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                cf_die(pline, "swift: expected a protocol property name");
            char propname[48];
            snprintf(propname, sizeof(propname), "%s", p->lex.t.text);
            sw_next(&p->lex);
            if (sw_protocol_prop_index(pr, propname) >= 0)
                cf_die(pline, "swift: duplicate protocol property '%s'", propname);
            if (pr->nprops == SW_MAX_PROTO_PROPS)
                cf_die(pline, "swift: too many properties in protocol '%s'", pr->name);
            sw_expect_sym(p, ":");
            int ptype = sw_parse_type(p);
            sw_expect_sym(p, "{");
            if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "get")))
                cf_die(pline, "swift: protocol property '%s' requires { get } or { get set }",
                       propname);
            sw_next(&p->lex);
            int settable = 0;
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "set")) {
                settable = 1;
                sw_next(&p->lex);
            }
            sw_expect_sym(p, "}");
            SwProtoProp *prop = &pr->props[pr->nprops++];
            snprintf(prop->name, sizeof(prop->name), "%s", propname);
            prop->type = ptype;
            prop->is_settable = settable;
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID &&
                   (!strcmp(p->lex.t.text, "let") || !strcmp(p->lex.t.text, "init"))) {
            cf_die(p->lex.t.line,
                   "swift: protocol let properties/initializers are not in the S4c subset");
        } else {
            cf_die(p->lex.t.line, "swift: expected 'func' or 'var' in protocol '%s'", pr->name);
        }
    }
    p->protocol_decl = saved_protocol_decl;
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
}

static void sw_extension_def(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* extension */
    if (p->lex.t.kind != SW_ID)
        cf_die(line, "swift: expected a protocol name after 'extension'");
    char pname[48];
    snprintf(pname, sizeof(pname), "%s", p->lex.t.text);
    sw_next(&p->lex);
    sw_reject_generic_suffix(p, "types", p->lex.t.line);
    SwProtocol *pr = sw_protocol_find(p, pname);
    if (!pr) {
        if (sw_struct_find(p, pname) || sw_class_find(p, pname) ||
            sw_enum_find(p, pname) || sw_actor_find(p, pname))
            cf_die(line, "swift: extensions on concrete types are not in the S4d subset");
        cf_die(line, "swift: unknown protocol '%s' in extension", pname);
    }
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ":"))
        cf_die(line, "swift: protocol extension constraints are not in the S4d subset");
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "where"))
        cf_die(line, "swift: protocol extension constraints are not in the S4d subset");
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        if (p->lex.t.kind == SW_EOF)
            cf_die(line, "swift: unterminated extension of '%s'", pr->name);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating"))
            cf_die(p->lex.t.line, "swift: mutating protocol extension methods are not in the S4d subset");
        if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")))
            cf_die(p->lex.t.line, "swift: expected 'func' in protocol extension");
        int mline = p->lex.t.line;
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID)
            cf_die(mline, "swift: expected a protocol extension method name");
        char mname[48];
        snprintf(mname, sizeof(mname), "%s", p->lex.t.text);
        sw_next(&p->lex);
        int mi = sw_protocol_method_index(pr, mname);
        if (mi < 0)
            cf_die(mline, "swift: protocol '%s' has no requirement '%s'", pr->name, mname);
        SwFunc *req = &pr->methods[mi];
        if (req->has_default)
            cf_die(mline, "swift: duplicate default implementation of '%s.%s'", pr->name, mname);
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
            if (!req->is_generic)
                cf_die(mline, "swift: default method '%s.%s' does not match the requirement",
                       pr->name, mname);
            int gi = sw_parse_generic_protocol_default(p, pr, req, mname, mline);
            SwGeneric *dg = &p->generics[gi];
            SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
            dg->body_pos = body.pos;
            dg->body_line = body.line;
            dg->body_tok = body.t;
            sw_skip_block(p);
            (void)sw_accept_sym(p, ";");
            continue;
        }
        if (req->is_generic)
            cf_die(mline, "swift: default method '%s.%s' does not match the requirement",
                   pr->name, mname);
        char params[16][48];
        int ptypes[16];
        unsigned nparams = 0;
        int ret_type = 0;
        int flat = sw_parse_signature(p, params, ptypes, &nparams, &ret_type, mline);
        if ((int)nparams != req->nparams || ret_type != req->ret_type ||
            flat != req->flat_arity)
            cf_die(mline, "swift: default method '%s.%s' does not match the requirement",
                   pr->name, mname);
        for (unsigned k = 0; k < nparams; k++)
            if (ptypes[k] != req->ptypes[k])
                cf_die(mline, "swift: default method '%s.%s' does not match the requirement",
                       pr->name, mname);
        if (g_cf.core_count >= MAX_CORES)
            cf_die(mline, "swift: too many functions for protocol default");
        req->core = g_cf.core_count++;
        req->has_default = 1;
        SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
        req->body_pos = body.pos;
        req->body_line = body.line;
        req->body_tok = body.t;
        sw_skip_block(p);
        (void)sw_accept_sym(p, ";");
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
}

static void sw_class_def(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* class */
    if (p->lex.t.kind != SW_ID) cf_die(line, "swift: expected a class name");
    char cname[48];
    snprintf(cname, sizeof(cname), "%s", p->lex.t.text);
    if (sw_class_find(p, cname) || sw_struct_find(p, cname) ||
        sw_enum_find(p, cname) || sw_actor_find(p, cname) ||
        sw_gen_type_find(p, cname))
        cf_die(line, "swift: duplicate type '%s'", cname);
    sw_next(&p->lex);
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
        sw_declare_generic_type(p, 3, cname, line);
        return;
    }
    if (p->class_count == SW_MAX_CLASSES) cf_die(line, "swift: too many classes");
    int idx = p->class_count;
    SwClass *cd = &p->classes[idx];
    memset(cd, 0, sizeof(*cd));
    snprintf(cd->name, sizeof(cd->name), "%s", cname);
    cd->type_id = sw_type_intern(p, SW_T_CLASS, idx, 0);
    p->class_count++;
    if (sw_accept_sym(p, ":"))
        sw_parse_proto_list(p, cd->protos, &cd->nproto, "class", cd->name, line);
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        if (p->lex.t.kind == SW_EOF)
            cf_die(line, "swift: unterminated class '%s'", cd->name);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "typealias")) {
            sw_parse_typealias(p, &cd->naliases, cd->alias_names,
                               cd->alias_types, line);
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating"))
            cf_die(p->lex.t.line, "swift: 'mutating' is not allowed on class methods");
        if (p->lex.t.kind == SW_ID &&
            (!strcmp(p->lex.t.text, "var") || !strcmp(p->lex.t.text, "let"))) {
            int fline = p->lex.t.line;
            int is_let = !strcmp(p->lex.t.text, "let");
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                cf_die(fline, "swift: expected a field name");
            char fname[48];
            snprintf(fname, sizeof(fname), "%s", p->lex.t.text);
            sw_next(&p->lex);
            if (cd->nfields == SW_MAX_FIELDS)
                cf_die(fline, "swift: too many fields in class '%s'", cd->name);
            if (sw_class_field_index(cd, fname) >= 0)
                cf_die(fline, "swift: duplicate field '%s'", fname);
            sw_expect_sym(p, ":");
            int ftype = sw_parse_type(p);
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "="))
                cf_die(fline, "swift: class field default values are not in the subset; assign in init");
            int fn = sw_type_nvals(p, ftype);
            if (fn > SW_MAX_WIRES || cd->total_nvals + fn > SW_MAX_WIRES)
                cf_die(fline, "swift: class '%s' exceeds the flattened field limit", cd->name);
            int fi = cd->nfields++;
            snprintf(cd->fields[fi].name, sizeof(cd->fields[fi].name), "%s", fname);
            cd->fields[fi].type = ftype;
            cd->fields[fi].is_let = is_let;
            cd->field_off[fi] = cd->total_nvals;
            cd->total_nvals += fn;
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "init")) {
            int iline = p->lex.t.line;
            if (cd->has_init) cf_die(iline, "swift: duplicate init in class '%s'", cd->name);
            sw_next(&p->lex);
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
                cd->has_init = 1;
                sw_declare_generic_method(p, &cd->init, "init", 3,
                                          (int)(cd - p->classes), -1, 0, iline);
                continue;
            }
            char params[16][48];
            int ptypes[16];
            unsigned nparams = 0;
            int ret_type = 0;
            int flat = sw_parse_signature(p, params, ptypes, &nparams, &ret_type, iline);
            if (flat + 1 > MAX_CALL_ARGS)
                cf_die(iline, "swift: too many flattened parameters in init of '%s'", cd->name);
            if (ret_type != 0 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "->"))
                cf_die(iline, "swift: init cannot declare a return type");
            cd->has_init = 1;
            sw_store_callable(&cd->init, "init", g_cf.core_count++, params, ptypes,
                              nparams, 0, flat);
            sw_skip_block(p);
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")) {
            int mline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                cf_die(mline, "swift: expected a method name");
            char mname[48];
            snprintf(mname, sizeof(mname), "%s", p->lex.t.text);
            sw_next(&p->lex);
            if (sw_class_method_index(cd, mname) >= 0)
                cf_die(mline, "swift: duplicate method '%s'", mname);
            if (cd->nmethods == SW_MAX_METHODS)
                cf_die(mline, "swift: too many methods in class '%s'", cd->name);
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
                SwFunc *m = &cd->methods[cd->nmethods++];
                sw_declare_generic_method(p, m, mname, 3, (int)(cd - p->classes),
                                          cd->nmethods - 1, 0, mline);
                continue;
            }
            char params[16][48];
            int ptypes[16];
            unsigned nparams = 0;
            int ret_type = 0;
            int flat = sw_parse_signature(p, params, ptypes, &nparams, &ret_type, mline);
            if (flat + 1 > MAX_CALL_ARGS)
                cf_die(mline, "swift: too many flattened parameters in method '%s'", mname);
            SwFunc *m = &cd->methods[cd->nmethods++];
            sw_store_callable(m, mname, g_cf.core_count++, params, ptypes,
                              nparams, ret_type, flat);
            sw_skip_block(p);
            (void)sw_accept_sym(p, ";");
        } else {
            cf_die(p->lex.t.line,
                   "swift: expected a field, init or func in class '%s'", cd->name);
        }
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
    if (cd->nfields > 0 && !cd->has_init)
        cf_die(line, "swift: class '%s' requires an explicit init", cd->name);
}

static void sw_actor_check_sig(SwActor *ac, const char *kind, SwFunc *f, int line) {
    for (int i = 0; i < f->nparams; i++)
        if (f->ptypes[i] != SW_TYPE_INT)
            cf_die(line, "swift: actor '%s' %s parameters must be Int in the S5b subset",
                   ac->name, kind);
    if (f->ret_type != SW_TYPE_INT)
        cf_die(line, "swift: actor '%s' %s return type must be Int in the S5b subset",
               ac->name, kind);
}

static void sw_actor_def(SwiftParser *p) {
    int line = p->lex.t.line;
    if (!(g_cf.cli_flags & CLI_VERILOG) &&
        (g_cf.target_arch != HOST_ARCH || g_cf.target_os != HOST_OS))
        cf_die(line, "swift: actors are only supported for native host and --verilog targets in S5b");
    sw_next(&p->lex);                       /* actor */
    if (p->lex.t.kind != SW_ID) cf_die(line, "swift: expected an actor name");
    if (p->actor_count == SW_MAX_ACTORS)
        cf_die(line, "swift: at most %d actors are supported", SW_MAX_ACTORS);
    char aname[48];
    snprintf(aname, sizeof(aname), "%s", p->lex.t.text);
    if (sw_actor_find(p, aname) || sw_struct_find(p, aname) ||
        sw_enum_find(p, aname) || sw_class_find(p, aname) ||
        sw_protocol_find(p, aname))
        cf_die(line, "swift: duplicate type '%s'", aname);
    if (p->actor_count == 0) {
        if (g_cf.core_count >= MAX_CORES)
            cf_die(line, "swift: too many functions for actor dispatch");
        p->actor_dispatch_core = (int)g_cf.core_count++;
        p->actor_reply_off = sw_actor_mailbox_alloc(p, "reply", SW_REPLY_DEPTH);
        p->actor_reply_ready = 1;
    }
    int idx = p->actor_count;
    SwActor *ac = &p->actors[idx];
    memset(ac, 0, sizeof(*ac));
    snprintf(ac->name, sizeof(ac->name), "%s", aname);
    ac->type_id = sw_type_intern(p, SW_T_ACTOR, idx, 0);
    p->actor_count++;
    sw_next(&p->lex);
    sw_reject_generic_suffix(p, "types", p->lex.t.line);
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ":"))
        cf_die(p->lex.t.line, "swift: actor inheritance/protocol conformance is not in the S5b subset");
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        if (p->lex.t.kind == SW_EOF)
            cf_die(line, "swift: unterminated actor '%s'", ac->name);
        if (p->lex.t.kind == SW_ID &&
            (!strcmp(p->lex.t.text, "var") || !strcmp(p->lex.t.text, "let"))) {
            int fline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                cf_die(fline, "swift: expected a field name");
            char fname[48];
            snprintf(fname, sizeof(fname), "%s", p->lex.t.text);
            sw_next(&p->lex);
            if (ac->nfields == SW_MAX_FIELDS)
                cf_die(fline, "swift: too many fields in actor '%s'", ac->name);
            if (sw_actor_field_index(ac, fname) >= 0)
                cf_die(fline, "swift: duplicate field '%s'", fname);
            sw_expect_sym(p, ":");
            int ftype = sw_parse_type(p);
            if (sw_is_array(p, ftype))
                cf_die(fline, "swift: array fields are not in the S6a subset");
            if (sw_is_string(p, ftype))
                cf_die(fline, "swift: string fields are not in the S7a subset");
            if (sw_optional_aggregate_leaf(p, ftype) >= 0)
                cf_die(fline, "swift: optional String/array fields in actors are not in the S11a subset");
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "="))
                cf_die(fline, "swift: actor field default values are not in the S5b subset; assign in init");
            int fn = sw_type_nvals(p, ftype);
            if (fn > SW_MAX_WIRES || ac->total_nvals + fn > SW_MAX_WIRES)
                cf_die(fline, "swift: actor '%s' exceeds the flattened field limit", ac->name);
            int fi = ac->nfields++;
            snprintf(ac->fields[fi].name, sizeof(ac->fields[fi].name), "%s", fname);
            ac->fields[fi].type = ftype;
            ac->field_off[fi] = ac->total_nvals;
            ac->total_nvals += fn;
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "init")) {
            int iline = p->lex.t.line;
            if (ac->has_init)
                cf_die(iline, "swift: duplicate init in actor '%s'", ac->name);
            sw_next(&p->lex);
            char params[16][48];
            int ptypes[16];
            unsigned nparams = 0;
            int ret_type = 0;
            int flat = sw_parse_signature(p, params, ptypes, &nparams, &ret_type, iline);
            if (ret_type != SW_TYPE_INT)
                cf_die(iline, "swift: actor init cannot declare a return type");
            ac->has_init = 1;
            sw_store_callable(&ac->init, "init", 0, params, ptypes, nparams, 0, flat);
            sw_actor_check_sig(ac, "init", &ac->init, iline);
            SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
            ac->init.body_pos = body.pos;
            ac->init.body_line = body.line;
            ac->init.body_tok = body.t;
            sw_skip_block(p);
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")) {
            int mline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                cf_die(mline, "swift: expected an actor method name");
            char mname[48];
            snprintf(mname, sizeof(mname), "%s", p->lex.t.text);
            sw_next(&p->lex);
            if (sw_actor_method_index(ac, mname) >= 0)
                cf_die(mline, "swift: duplicate actor method '%s'", mname);
            if (ac->nmethods == SW_MAX_METHODS)
                cf_die(mline, "swift: too many methods in actor '%s'", ac->name);
            char params[16][48];
            int ptypes[16];
            unsigned nparams = 0;
            int ret_type = 0;
            int flat = sw_parse_signature(p, params, ptypes, &nparams, &ret_type, mline);
            SwFunc *m = &ac->methods[ac->nmethods++];
            sw_store_callable(m, mname, 0, params, ptypes, nparams, ret_type, flat);
            sw_actor_check_sig(ac, "method", m, mline);
            SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
            m->body_pos = body.pos;
            m->body_line = body.line;
            m->body_tok = body.t;
            sw_skip_block(p);
            (void)sw_accept_sym(p, ";");
        } else {
            cf_die(p->lex.t.line,
                   "swift: expected a field, init or func in actor '%s'", ac->name);
        }
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
    if (ac->nfields > 0 && !ac->has_init)
        cf_die(line, "swift: actor '%s' requires an explicit init", ac->name);
}

static void sw_declare_generic_function(SwiftParser *p, SwToken name, int line) {
    if (!strcmp(name.text, "main"))
        cf_die(line, "swift: define functions other than main; top-level code is the entry");
    if (p->generic_count == SW_MAX_GENERICS)
        cf_die(line, "swift: too many generic functions");
    int gi = p->generic_count;
    SwGeneric *g = &p->generics[gi];
    memset(g, 0, sizeof(*g));
    snprintf(g->name, sizeof(g->name), "%s", name.text);
    g->line = line;

    sw_parse_type_param_list(p, g, name.text, line);
    p->generic_decl = gi;
    p->inout_allowed = 1;
    unsigned nparams = 0;
    int ret_type = 0;
    (void)sw_parse_signature(p, g->pnames, g->ptypes, &nparams, &ret_type, line);
    p->inout_allowed = 0;
    sw_parse_where_clause(p, g->ntypes, g->tnames, g->nconstraints,
                          g->constraints, &g->neq, g->eq_lhs, g->eq_rhs, line);
    p->generic_decl = -1;
    g->nparams = (int)nparams;
    g->ret_type = ret_type;
    g->inout_mask = p->sig_inout_mask;
    for (int k = 0; k < g->ntypes; k++) {
        int used = 0;
        for (int i = 0; i < g->nparams; i++)
            if (sw_is_param(p, g->ptypes[i]) && p->types[g->ptypes[i]].ref == k)
                used = 1;
        if (!used)
            cf_die(line, "swift: cannot infer generic type parameter '%s' for '%s'",
                   g->tnames[k], g->name);
    }
    SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
    g->body_pos = body.pos;
    g->body_line = body.line;
    g->body_tok = body.t;
    sw_skip_block(p);
    (void)sw_accept_sym(p, ";");
    p->generic_count++;
}

static void sw_declare_function(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* func */
    if (p->lex.t.kind != SW_ID) cf_die(p->lex.t.line, "swift: expected a function name");
    SwToken name = p->lex.t;
    if (sw_func(p, name.text) || sw_generic(p, name.text))
        cf_die(line, "swift: duplicate function '%s'", name.text);
    sw_next(&p->lex);
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
        sw_declare_generic_function(p, name, line);
        return;
    }
    if (p->func_count == SW_MAX_FUNCS) cf_die(line, "swift: too many functions");
    SwFunc *f = &p->funcs[p->func_count];
    memset(f, 0, sizeof(*f));
    snprintf(f->name, sizeof(f->name), "%s", name.text);
    char params[16][48];
    int ptypes[16];
    unsigned nparams = 0;
    int ret_type = 0;
    p->inout_allowed = 1;
    int flat = sw_parse_signature(p, params, ptypes, &nparams, &ret_type, line);
    p->inout_allowed = 0;
    f->core = g_cf.core_count++;
    f->nparams = (int)nparams;
    for (unsigned i = 0; i < nparams; i++) {
        snprintf(f->pnames[i], sizeof(f->pnames[0]), "%s", params[i]);
        f->ptypes[i] = ptypes[i];
    }
    f->ret_type = ret_type;
    f->flat_arity = flat;
    f->inout_mask = p->sig_inout_mask;
    p->func_count++;
    sw_skip_block(p);
    (void)sw_accept_sym(p, ";");
}

static void sw_emit_free_function_body(SwiftParser *p, const char *func_name,
                                       const char *core_name, unsigned core_id,
                                       char params[16][48], int ptypes[16],
                                       unsigned nparams, int ret_type, int flat,
                                       unsigned inout_mask, int line) {
    if (sw_type_nvals(p, ret_type) > 1) sw_ensure_retbuf(p);
    IPCore *core = &g_cf.cores[core_id];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), "%s", core_name);
    if (!strcmp(func_name, "main"))
        cf_die(line, "swift: define functions other than main; top-level code is the entry");
    core->is_defined = true;
    core->is_static = true;
    core->ret_type = (CType){.base = TY_I64};
    core->num_params = (uint8_t)flat;
    core->param_offset = cf_reserve_param_types((uint8_t)flat);
    for (int i = 0; i < flat; i++)
        g_cf.param_types[core->param_offset + i] = (CType){.base = TY_I64};
    for (int i = 0; i < flat; i++) (void)sw_new_slot(core);

    IPCore *saved_core = p->core;
    unsigned saved_vars = p->var_count;
    int saved_ret = p->cur_ret_type;
    int saved_top = p->in_top_level;
    int saved_val = p->in_value_method;
    int saved_mut = p->in_mutating_method;
    int saved_actor = p->in_actor_method;
    int saved_ninout = p->ninout_count;
    p->core = core;
    p->var_count = 0;
    p->cur_ret_type = ret_type;
    p->in_top_level = 0;
    p->in_value_method = 0;
    p->in_mutating_method = 0;
    p->in_actor_method = 0;
    p->ninout_count = 0;
    core->start_node = g_cf.node_count;
    int slot = 0;
    for (unsigned i = 0; i < nparams; i++) {
        SwVar *v = &p->vars[p->var_count++];
        memset(v, 0, sizeof(*v));
        snprintf(v->name, sizeof(v->name), "%s", params[i]);
        v->type = ptypes[i];
        v->n = sw_type_nvals(p, ptypes[i]);
        for (int j = 0; j < v->n; j++) v->slots[j] = (unsigned)slot++;
        if (sw_is_array(p, ptypes[i]) && ((inout_mask >> i) & 1u)) {
            /* S6d: borrow the caller's pointer/count so element writes
             * land in the caller's storage; no private copy is made.
             * S6f: remember the count slot so the return path can send
             * the live count back for whole-array replacement. */
            v->is_inout = 1;
            if (p->ninout_count == 16)
                cf_die(line, "swift: too many inout parameters");
            p->inout_count_slots[p->ninout_count++] = v->slots[1];
            continue;
        }
        sw_copy_value_param(p, v, ptypes[i], line);
    }
    sw_block(p);
    sw_emit_return(p, 0, (SwVal){0}, line);
    core->end_node = g_cf.node_count;
    p->core = saved_core;
    p->var_count = saved_vars;
    p->cur_ret_type = saved_ret;
    p->in_top_level = saved_top;
    p->in_value_method = saved_val;
    p->in_mutating_method = saved_mut;
    p->in_actor_method = saved_actor;
    p->ninout_count = saved_ninout;
}

static void sw_emit_class_callable(SwiftParser *p, SwClass *cd, SwFunc *f,
                                   char params[16][48], int ptypes[16],
                                   unsigned nparams, int line, int gen_idx);
static void sw_emit_value_callable(SwiftParser *p, const char *type_name,
                                   int type_id, SwFunc *f, char params[16][48],
                                   int ptypes[16], unsigned nparams, int line,
                                   int gen_idx);
static void sw_emit_default_callable(SwiftParser *p, SwProtocol *pr, SwFunc *f,
                                     char params[16][48], int ptypes[16],
                                     unsigned nparams, int line);

static int sw_emit_generic_type_pending(SwiftParser *p) {
    int did = 0;
    int saved_gen = p->gen_active_generic;
    int saved_tpl = p->type_gen_active;
    int saved_types[SW_MAX_GEN_PARAMS];
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        saved_types[k] = p->type_gen_active_types[k];
    p->gen_active_generic = -1;
    for (int i = 0; i < p->struct_count; i++) {
        SwStruct *sd = &p->structs[i];
        if (!sd->from_generic) continue;
        for (int mi = 0; mi < sd->nmethods; mi++) {
            SwFunc *m = &sd->methods[mi];
            if (m->is_emitted) continue;
            SwSave saved_lex = {p->lex.pos, p->lex.line, p->lex.t};
            p->type_gen_active = sd->gen_tpl;
            for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
                p->type_gen_active_types[k] = sd->gen_types[k];
            p->lex.pos = m->body_pos;
            p->lex.line = m->body_line;
            p->lex.t = m->body_tok;
            sw_emit_value_callable(p, sd->name, sd->type_id, m, m->pnames,
                                   m->ptypes, (unsigned)m->nparams,
                                   m->body_line, -1);
            m->is_emitted = 1;
            p->lex.pos = saved_lex.pos;
            p->lex.line = saved_lex.line;
            p->lex.t = saved_lex.t;
            did++;
        }
    }
    for (int i = 0; i < p->enum_count; i++) {
        SwEnum *en = &p->enums[i];
        if (!en->from_generic) continue;
        for (int mi = 0; mi < en->nmethods; mi++) {
            SwFunc *m = &en->methods[mi];
            if (m->is_emitted) continue;
            SwSave saved_lex = {p->lex.pos, p->lex.line, p->lex.t};
            p->type_gen_active = en->gen_tpl;
            for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
                p->type_gen_active_types[k] = en->gen_types[k];
            p->lex.pos = m->body_pos;
            p->lex.line = m->body_line;
            p->lex.t = m->body_tok;
            sw_emit_value_callable(p, en->name, en->type_id, m, m->pnames,
                                   m->ptypes, (unsigned)m->nparams,
                                   m->body_line, -1);
            m->is_emitted = 1;
            p->lex.pos = saved_lex.pos;
            p->lex.line = saved_lex.line;
            p->lex.t = saved_lex.t;
            did++;
        }
    }
    for (int i = 0; i < p->class_count; i++) {
        SwClass *cd = &p->classes[i];
        if (!cd->from_generic) continue;
        if (cd->has_init && !cd->init.is_generic && !cd->init.is_emitted) {
            SwFunc *m = &cd->init;
            SwSave saved_lex = {p->lex.pos, p->lex.line, p->lex.t};
            p->type_gen_active = cd->gen_tpl;
            for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
                p->type_gen_active_types[k] = cd->gen_types[k];
            p->lex.pos = m->body_pos;
            p->lex.line = m->body_line;
            p->lex.t = m->body_tok;
            sw_emit_class_callable(p, cd, m, m->pnames, m->ptypes,
                                   (unsigned)m->nparams, m->body_line, -1);
            m->is_emitted = 1;
            p->lex.pos = saved_lex.pos;
            p->lex.line = saved_lex.line;
            p->lex.t = saved_lex.t;
            did++;
        }
        for (int mi = 0; mi < cd->nmethods; mi++) {
            SwFunc *m = &cd->methods[mi];
            if (m->is_emitted) continue;
            SwSave saved_lex = {p->lex.pos, p->lex.line, p->lex.t};
            p->type_gen_active = cd->gen_tpl;
            for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
                p->type_gen_active_types[k] = cd->gen_types[k];
            p->lex.pos = m->body_pos;
            p->lex.line = m->body_line;
            p->lex.t = m->body_tok;
            sw_emit_class_callable(p, cd, m, m->pnames, m->ptypes,
                                   (unsigned)m->nparams, m->body_line, -1);
            m->is_emitted = 1;
            p->lex.pos = saved_lex.pos;
            p->lex.line = saved_lex.line;
            p->lex.t = saved_lex.t;
            did++;
        }
    }
    p->gen_active_generic = saved_gen;
    p->type_gen_active = saved_tpl;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->type_gen_active_types[k] = saved_types[k];
    return did;
}

static void sw_emit_generic_instance(SwiftParser *p, int idx) {
    SwFunc *f = &p->gen_inst[idx];
    int gi = p->gen_inst_generic[idx];
    SwGeneric *g = &p->generics[gi];
    int saved_gen = p->gen_active_generic;
    int saved_types[SW_MAX_GEN_PARAMS];
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        saved_types[k] = p->gen_active_types[k];
    int saved_tpl = p->type_gen_active;
    int saved_tpl_types[SW_MAX_GEN_PARAMS];
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        saved_tpl_types[k] = p->type_gen_active_types[k];
    p->type_gen_active = -1;
    if (g->owner_kind == 1) {
        SwStruct *owner = &p->structs[g->owner_index];
        if (owner->from_generic) {
            p->type_gen_active = owner->gen_tpl;
            for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
                p->type_gen_active_types[k] = owner->gen_types[k];
        }
    } else if (g->owner_kind == 2) {
        SwEnum *owner = &p->enums[g->owner_index];
        if (owner->from_generic) {
            p->type_gen_active = owner->gen_tpl;
            for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
                p->type_gen_active_types[k] = owner->gen_types[k];
        }
    } else if (g->owner_kind == 3) {
        SwClass *owner = &p->classes[g->owner_index];
        if (owner->from_generic) {
            p->type_gen_active = owner->gen_tpl;
            for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
                p->type_gen_active_types[k] = owner->gen_types[k];
        }
    }
    p->gen_active_generic = gi;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->gen_active_types[k] = k < g->ntypes ? p->gen_inst_types[idx][k] : 0;
    SwSave saved_lex = {p->lex.pos, p->lex.line, p->lex.t};
    p->lex.pos = g->body_pos;
    p->lex.line = g->body_line;
    p->lex.t = g->body_tok;
    if (g->owner_kind == 0) {
        char core_name[96];
        snprintf(core_name, sizeof(core_name), "__generic_%s_%d", g->name, idx);
        sw_emit_free_function_body(p, g->name, core_name, f->core, g->pnames,
                                   f->ptypes, (unsigned)g->nparams, f->ret_type,
                                   f->flat_arity, f->inout_mask, g->line);
    } else if (g->owner_kind == 1) {
        SwStruct *sd = &p->structs[g->owner_index];
        sw_emit_value_callable(p, sd->name, sd->type_id, f, g->pnames,
                               f->ptypes, (unsigned)g->nparams, g->line, idx);
    } else if (g->owner_kind == 2) {
        SwEnum *en = &p->enums[g->owner_index];
        sw_emit_value_callable(p, en->name, en->type_id, f, g->pnames,
                               f->ptypes, (unsigned)g->nparams, g->line, idx);
    } else if (g->owner_kind == 6) {
        SwProtocol *pr = &p->protocols[g->owner_index];
        sw_emit_default_callable(p, pr, f, g->pnames, f->ptypes,
                                 (unsigned)g->nparams, g->line);
    } else {
        SwClass *cd = &p->classes[g->owner_index];
        sw_emit_class_callable(p, cd, f, g->pnames, f->ptypes,
                               (unsigned)g->nparams, g->line, idx);
    }
    p->lex.pos = saved_lex.pos;
    p->lex.line = saved_lex.line;
    p->lex.t = saved_lex.t;
    p->gen_active_generic = saved_gen;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->gen_active_types[k] = saved_types[k];
    p->type_gen_active = saved_tpl;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->type_gen_active_types[k] = saved_tpl_types[k];
}

static void sw_function(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                        /* func */
    if (p->lex.t.kind != SW_ID) cf_die(p->lex.t.line, "swift: expected a function name");
    SwToken name = p->lex.t;
    sw_next(&p->lex);
    if (sw_generic(p, name.text)) {
        /* S8a: generic bodies are emitted once per instantiation after
         * top-level emission, so skip the definition in pass 2a. */
        while (p->lex.t.kind != SW_EOF &&
               !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")))
            sw_next(&p->lex);
        if (p->lex.t.kind == SW_EOF)
            cf_die(p->lex.t.line, "swift: unterminated definition");
        sw_skip_block(p);
        (void)sw_accept_sym(p, ";");
        return;
    }
    SwFunc *f = sw_func(p, name.text);
    if (!f) cf_die(line, "swift: undeclared function '%s'", name.text);
    char params[16][48];
    int ptypes[16];
    unsigned nparams = 0;
    int ret_type = 0;
    p->inout_allowed = 1;
    int flat = sw_parse_signature(p, params, ptypes, &nparams, &ret_type, line);
    p->inout_allowed = 0;
    f->nparams = (int)nparams;
    for (unsigned i = 0; i < nparams; i++) {
        snprintf(f->pnames[i], sizeof(f->pnames[0]), "%s", params[i]);
        f->ptypes[i] = ptypes[i];
    }
    f->ret_type = ret_type;
    f->flat_arity = flat;
    f->inout_mask = p->sig_inout_mask;
    sw_emit_free_function_body(p, name.text, name.text, f->core, params, ptypes,
                               nparams, ret_type, flat, f->inout_mask, line);
}

static void sw_check_callable_sig(SwFunc *f, int ptypes[16], unsigned nparams,
                                  int ret_type, int line) {
    if ((int)nparams != f->nparams)
        cf_die(line, "swift: method '%s' signature changed between passes", f->name);
    for (unsigned i = 0; i < nparams; i++)
        if (ptypes[i] != f->ptypes[i])
            cf_die(line, "swift: method '%s' parameter type changed between passes", f->name);
    if (ret_type != f->ret_type)
        cf_die(line, "swift: method '%s' return type changed between passes", f->name);
}

static void sw_emit_default_callable(SwiftParser *p, SwProtocol *pr, SwFunc *f,
                                     char params[16][48], int ptypes[16],
                                     unsigned nparams, int line) {
    IPCore *core = &g_cf.cores[f->core];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), "__proto_default_%s_%s",
             pr->name, f->name);
    core->is_defined = true;
    core->is_static = true;
    core->ret_type = (CType){.base = TY_I64};
    int flat = 0;
    for (unsigned i = 0; i < nparams; i++) flat += sw_type_nvals(p, ptypes[i]);
    if (flat + 2 > MAX_CALL_ARGS)
        cf_die(line, "swift: too many flattened parameters in default method '%s.%s'",
               pr->name, f->name);
    core->num_params = (uint8_t)(flat + 2);
    core->param_offset = cf_reserve_param_types(core->num_params);
    for (int i = 0; i < flat + 2; i++)
        g_cf.param_types[core->param_offset + (unsigned)i] = (CType){.base = TY_I64};
    for (int i = 0; i < flat + 2; i++) (void)sw_new_slot(core);

    IPCore *saved_core = p->core;
    unsigned saved_vars = p->var_count;
    int saved_ret = p->cur_ret_type;
    int saved_top = p->in_top_level;
    p->core = core;
    p->var_count = 0;
    p->ninout_count = 0;
    p->cur_ret_type = f->ret_type;
    p->in_top_level = 0;
    core->start_node = g_cf.node_count;
    SwVar *selfv = &p->vars[p->var_count++];
    memset(selfv, 0, sizeof(*selfv));
    snprintf(selfv->name, sizeof(selfv->name), "self");
    selfv->type = pr->type_id;
    selfv->n = 2;
    selfv->slots[0] = 0;
    selfv->slots[1] = 1;
    int slot = 2;
    for (unsigned i = 0; i < nparams; i++) {
        SwVar *v = &p->vars[p->var_count++];
        memset(v, 0, sizeof(*v));
        snprintf(v->name, sizeof(v->name), "%s", params[i]);
        v->type = ptypes[i];
        v->n = sw_type_nvals(p, ptypes[i]);
        for (int j = 0; j < v->n; j++) v->slots[j] = (unsigned)slot++;
        sw_copy_value_param(p, v, ptypes[i], line);
    }
    sw_block(p);
    sw_emit_return(p, 0, (SwVal){0}, line);
    core->end_node = g_cf.node_count;
    p->core = saved_core;
    p->var_count = saved_vars;
    p->cur_ret_type = saved_ret;
    p->in_top_level = saved_top;
}

static void sw_extension_functions(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* extension */
    if (p->lex.t.kind != SW_ID)
        cf_die(line, "swift: expected a protocol name after 'extension'");
    char pname[48];
    snprintf(pname, sizeof(pname), "%s", p->lex.t.text);
    sw_next(&p->lex);
    SwProtocol *pr = sw_protocol_find(p, pname);
    if (!pr) {
        if (sw_struct_find(p, pname) || sw_class_find(p, pname) ||
            sw_enum_find(p, pname) || sw_actor_find(p, pname))
            cf_die(line, "swift: extensions on concrete types are not in the S4d subset");
        cf_die(line, "swift: unknown protocol '%s' in extension", pname);
    }
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        if (p->lex.t.kind == SW_EOF)
            cf_die(line, "swift: unterminated extension of '%s'", pr->name);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating"))
            cf_die(p->lex.t.line, "swift: mutating protocol extension methods are not in the S4d subset");
        int mline = p->lex.t.line;
        if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")))
            cf_die(mline, "swift: expected 'func' in protocol extension");
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID)
            cf_die(mline, "swift: expected a protocol extension method name");
        char mname[48];
        snprintf(mname, sizeof(mname), "%s", p->lex.t.text);
        sw_next(&p->lex);
        int mi = sw_protocol_method_index(pr, mname);
        if (mi < 0)
            cf_die(mline, "swift: protocol '%s' has no requirement '%s'", pr->name, mname);
        SwFunc *req = &pr->methods[mi];
        if (req->is_generic) {
            sw_parse_generic_skip(p);
            continue;
        }
        char params[16][48];
        int ptypes[16];
        unsigned nparams = 0;
        int ret_type = 0;
        (void)sw_parse_signature(p, params, ptypes, &nparams, &ret_type, mline);
        sw_check_callable_sig(req, ptypes, nparams, ret_type, mline);
        if (!req->has_default)
            cf_die(mline, "swift: internal: missing default core for '%s.%s'",
                   pr->name, mname);
        sw_emit_default_callable(p, pr, req, params, ptypes, nparams, mline);
        (void)sw_accept_sym(p, ";");
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
}

static void sw_emit_class_callable(SwiftParser *p, SwClass *cd, SwFunc *f,
                                   char params[16][48], int ptypes[16],
                                   unsigned nparams, int line, int gen_idx) {
    IPCore *core = &g_cf.cores[f->core];
    cf_reset_core(core);
    if (gen_idx >= 0)
        snprintf(core->name, sizeof(core->name), "__generic_%s_%s_%d",
                 cd->name, f->name, gen_idx);
    else
        snprintf(core->name, sizeof(core->name), "%s_%s", cd->name, f->name);
    core->is_defined = true;
    core->is_static = true;
    core->ret_type = (CType){.base = TY_I64};
    int flat = 0;
    for (unsigned i = 0; i < nparams; i++) flat += sw_type_nvals(p, ptypes[i]);
    if (flat + 1 > MAX_CALL_ARGS)
        cf_die(line, "swift: too many flattened arguments in '%s'", core->name);
    core->num_params = (uint8_t)(flat + 1);
    core->param_offset = cf_reserve_param_types(core->num_params);
    for (int i = 0; i < flat + 1; i++)
        g_cf.param_types[core->param_offset + (unsigned)i] = (CType){.base = TY_I64};
    for (int i = 0; i < flat + 1; i++) (void)sw_new_slot(core);

    IPCore *saved_core = p->core;
    unsigned saved_vars = p->var_count;
    int saved_ret = p->cur_ret_type;
    int saved_top = p->in_top_level;
    int saved_val = p->in_value_method;
    int saved_mut = p->in_mutating_method;
    p->core = core;
    p->var_count = 0;
    p->ninout_count = 0;
    p->cur_ret_type = f->ret_type;
    p->in_top_level = 0;
    p->in_value_method = 0;
    p->in_mutating_method = 0;
    core->start_node = g_cf.node_count;
    SwVar *selfv = &p->vars[p->var_count++];
    memset(selfv, 0, sizeof(*selfv));
    snprintf(selfv->name, sizeof(selfv->name), "self");
    selfv->type = cd->type_id;
    selfv->n = 1;
    selfv->slots[0] = 0;
    int slot = 1;
    for (unsigned i = 0; i < nparams; i++) {
        SwVar *v = &p->vars[p->var_count++];
        memset(v, 0, sizeof(*v));
        snprintf(v->name, sizeof(v->name), "%s", params[i]);
        v->type = ptypes[i];
        v->n = sw_type_nvals(p, ptypes[i]);
        for (int j = 0; j < v->n; j++) v->slots[j] = (unsigned)slot++;
        sw_copy_value_param(p, v, ptypes[i], line);
    }
    sw_block(p);
    sw_emit_return(p, 0, (SwVal){0}, line);
    core->end_node = g_cf.node_count;
    p->core = saved_core;
    p->var_count = saved_vars;
    p->cur_ret_type = saved_ret;
    p->in_top_level = saved_top;
    p->in_value_method = saved_val;
    p->in_mutating_method = saved_mut;
}

static void sw_class_functions(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);
    if (p->lex.t.kind != SW_ID) cf_die(line, "swift: expected a class name");
    char cname[48];
    snprintf(cname, sizeof(cname), "%s", p->lex.t.text);
    SwClass *cd = sw_class_find(p, cname);
    if (!cd) cf_die(line, "swift: undeclared class '%s'", cname);
    sw_next(&p->lex);
    if (sw_accept_sym(p, ":")) {
        while (p->lex.t.kind != SW_EOF &&
               !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")))
            sw_next(&p->lex);
    }
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "typealias")) {
            sw_next(&p->lex);
            if (p->lex.t.kind == SW_ID) sw_next(&p->lex);
            if (sw_accept_sym(p, "=")) (void)sw_parse_type(p);
            (void)sw_accept_sym(p, ";");
            continue;
        }
        if (p->lex.t.kind == SW_ID &&
            (!strcmp(p->lex.t.text, "var") || !strcmp(p->lex.t.text, "let"))) {
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID) cf_die(p->lex.t.line, "swift: expected a field name");
            sw_next(&p->lex);
            sw_expect_sym(p, ":");
            (void)sw_parse_type(p);
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "init")) {
            int iline = p->lex.t.line;
            if (!cd->has_init) cf_die(iline, "swift: undeclared init");
            sw_next(&p->lex);
            if (cd->init.is_generic) {
                sw_parse_generic_skip(p);
                continue;
            }
            char params[16][48];
            int ptypes[16];
            unsigned nparams = 0;
            int ret_type = 0;
            (void)sw_parse_signature(p, params, ptypes, &nparams, &ret_type, iline);
            sw_check_callable_sig(&cd->init, ptypes, nparams, ret_type, iline);
            sw_emit_class_callable(p, cd, &cd->init, params, ptypes, nparams, iline, -1);
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")) {
            int mline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID) cf_die(mline, "swift: expected a method name");
            char mname[48];
            snprintf(mname, sizeof(mname), "%s", p->lex.t.text);
            sw_next(&p->lex);
            int mi = sw_class_method_index(cd, mname);
            if (mi < 0) cf_die(mline, "swift: undeclared method '%s'", mname);
            SwFunc *m = &cd->methods[mi];
            if (m->is_generic) {
                sw_parse_generic_skip(p);
                continue;
            }
            char params[16][48];
            int ptypes[16];
            unsigned nparams = 0;
            int ret_type = 0;
            (void)sw_parse_signature(p, params, ptypes, &nparams, &ret_type, mline);
            sw_check_callable_sig(m, ptypes, nparams, ret_type, mline);
            sw_emit_class_callable(p, cd, m, params, ptypes, nparams, mline, -1);
            (void)sw_accept_sym(p, ";");
        } else {
            cf_die(p->lex.t.line, "swift: expected a field, init or func in class '%s'",
                   cd->name);
        }
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
}

static void sw_emit_value_callable(SwiftParser *p, const char *type_name,
                                   int type_id, SwFunc *f, char params[16][48],
                                   int ptypes[16], unsigned nparams, int line,
                                   int gen_idx) {
    IPCore *core = &g_cf.cores[f->core];
    cf_reset_core(core);
    if (gen_idx >= 0)
        snprintf(core->name, sizeof(core->name), "__generic_%s_%s_%d",
                 type_name, f->name, gen_idx);
    else
        snprintf(core->name, sizeof(core->name), "%s_%s", type_name, f->name);
    core->is_defined = true;
    core->is_static = true;
    core->ret_type = (CType){.base = TY_I64};
    int self_n = sw_type_nvals(p, type_id);
    int flat = 0;
    for (unsigned i = 0; i < nparams; i++) flat += sw_type_nvals(p, ptypes[i]);
    int total = self_n + flat;
    if (total > MAX_CALL_ARGS)
        cf_die(line, "swift: too many flattened parameters in '%s'", core->name);
    core->num_params = (uint8_t)total;
    core->param_offset = cf_reserve_param_types(core->num_params);
    for (int i = 0; i < total; i++)
        g_cf.param_types[core->param_offset + (unsigned)i] = (CType){.base = TY_I64};
    for (int i = 0; i < total; i++) (void)sw_new_slot(core);

    IPCore *saved_core = p->core;
    unsigned saved_vars = p->var_count;
    int saved_ret = p->cur_ret_type;
    int saved_val = p->in_value_method;
    int saved_top = p->in_top_level;
    int saved_mut = p->in_mutating_method;
    int saved_mut_self = p->mut_self_n;
    p->core = core;
    p->var_count = 0;
    p->ninout_count = 0;
    p->cur_ret_type = f->ret_type;
    p->in_top_level = 0;
    core->start_node = g_cf.node_count;
    SwVar *selfv = &p->vars[p->var_count++];
    memset(selfv, 0, sizeof(*selfv));
    snprintf(selfv->name, sizeof(selfv->name), "self");
    selfv->type = type_id;
    selfv->n = self_n;
    for (int j = 0; j < self_n; j++) selfv->slots[j] = (unsigned)j;
    int slot = self_n;
    for (unsigned i = 0; i < nparams; i++) {
        SwVar *v = &p->vars[p->var_count++];
        memset(v, 0, sizeof(*v));
        snprintf(v->name, sizeof(v->name), "%s", params[i]);
        v->type = ptypes[i];
        v->n = sw_type_nvals(p, ptypes[i]);
        for (int j = 0; j < v->n; j++) v->slots[j] = (unsigned)slot++;
        sw_copy_value_param(p, v, ptypes[i], line);
    }
    p->in_value_method = 1;
    p->in_mutating_method = f->is_mutating;
    p->mut_self_n = f->is_mutating ? self_n : 0;
    sw_block(p);
    p->in_value_method = saved_val;
    sw_emit_return(p, 0, (SwVal){0}, line);
    p->in_mutating_method = saved_mut;
    p->mut_self_n = saved_mut_self;
    core->end_node = g_cf.node_count;
    p->core = saved_core;
    p->var_count = saved_vars;
    p->cur_ret_type = saved_ret;
    p->in_top_level = saved_top;
}

static void sw_struct_functions(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);
    if (p->lex.t.kind != SW_ID) cf_die(line, "swift: expected a struct name");
    char sname[48];
    snprintf(sname, sizeof(sname), "%s", p->lex.t.text);
    SwStruct *sd = sw_struct_find(p, sname);
    if (!sd) cf_die(line, "swift: undeclared struct '%s'", sname);
    sw_next(&p->lex);
    if (sw_accept_sym(p, ":")) {
        while (p->lex.t.kind != SW_EOF &&
               !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")))
            sw_next(&p->lex);
    }
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        if (p->lex.t.kind == SW_EOF)
            cf_die(line, "swift: unterminated struct '%s'", sd->name);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "typealias")) {
            sw_next(&p->lex);
            if (p->lex.t.kind == SW_ID) sw_next(&p->lex);
            if (sw_accept_sym(p, "=")) (void)sw_parse_type(p);
            (void)sw_accept_sym(p, ";");
            continue;
        }
        int is_mutating = 0;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating")) {
            is_mutating = 1;
            sw_next(&p->lex);
        }
        if (!is_mutating && p->lex.t.kind == SW_ID &&
            (!strcmp(p->lex.t.text, "var") || !strcmp(p->lex.t.text, "let"))) {
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID) cf_die(p->lex.t.line, "swift: expected a field name");
            sw_next(&p->lex);
            sw_expect_sym(p, ":");
            (void)sw_parse_type(p);
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")) {
            int mline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID) cf_die(mline, "swift: expected a struct method name");
            char mname[48];
            snprintf(mname, sizeof(mname), "%s", p->lex.t.text);
            sw_next(&p->lex);
            int mi = sw_struct_method_index(sd, mname);
            if (mi < 0) cf_die(mline, "swift: undeclared method '%s'", mname);
            SwFunc *m = &sd->methods[mi];
            if (m->is_generic) {
                sw_parse_generic_skip(p);
                continue;
            }
            char params[16][48];
            int ptypes[16];
            unsigned nparams = 0;
            int ret_type = 0;
            (void)sw_parse_signature(p, params, ptypes, &nparams, &ret_type, mline);
            sw_check_callable_sig(m, ptypes, nparams, ret_type, mline);
            if (is_mutating != m->is_mutating)
                cf_die(mline, "swift: method '%s' mutating flag changed between passes", mname);
            sw_emit_value_callable(p, sd->name, sd->type_id, m, params, ptypes,
                                   nparams, mline, -1);
            (void)sw_accept_sym(p, ";");
        } else {
            cf_die(p->lex.t.line, "swift: expected a field or func in struct '%s'", sd->name);
        }
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
}

static void sw_enum_functions(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);
    if (p->lex.t.kind != SW_ID) cf_die(line, "swift: expected an enum name");
    char ename[48];
    snprintf(ename, sizeof(ename), "%s", p->lex.t.text);
    SwEnum *en = sw_enum_find(p, ename);
    if (!en) cf_die(line, "swift: undeclared enum '%s'", ename);
    sw_next(&p->lex);
    if (sw_accept_sym(p, ":")) {
        while (p->lex.t.kind != SW_EOF &&
               !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")))
            sw_next(&p->lex);
    }
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        if (p->lex.t.kind == SW_EOF)
            cf_die(line, "swift: unterminated enum '%s'", en->name);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "typealias")) {
            sw_next(&p->lex);
            if (p->lex.t.kind == SW_ID) sw_next(&p->lex);
            if (sw_accept_sym(p, "=")) (void)sw_parse_type(p);
            (void)sw_accept_sym(p, ";");
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "case")) {
            sw_next(&p->lex);
            while (p->lex.t.kind != SW_EOF &&
                   !(p->lex.t.kind == SW_ID && (!strcmp(p->lex.t.text, "case") ||
                                                !strcmp(p->lex.t.text, "func") ||
                                                !strcmp(p->lex.t.text, "mutating"))) &&
                   !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}")))
                sw_next(&p->lex);
            continue;
        }
        int is_mutating = 0;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating")) {
            is_mutating = 1;
            sw_next(&p->lex);
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")) {
            int mline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID) cf_die(mline, "swift: expected an enum method name");
            char mname[48];
            snprintf(mname, sizeof(mname), "%s", p->lex.t.text);
            sw_next(&p->lex);
            int mi = sw_enum_method_index(en, mname);
            if (mi < 0) cf_die(mline, "swift: undeclared method '%s'", mname);
            SwFunc *m = &en->methods[mi];
            if (m->is_generic) {
                sw_parse_generic_skip(p);
                continue;
            }
            char params[16][48];
            int ptypes[16];
            unsigned nparams = 0;
            int ret_type = 0;
            (void)sw_parse_signature(p, params, ptypes, &nparams, &ret_type, mline);
            sw_check_callable_sig(m, ptypes, nparams, ret_type, mline);
            if (is_mutating != m->is_mutating)
                cf_die(mline, "swift: method '%s' mutating flag changed between passes", mname);
            sw_emit_value_callable(p, en->name, en->type_id, m, params, ptypes,
                                   nparams, mline, -1);
            (void)sw_accept_sym(p, ";");
        } else {
            cf_die(p->lex.t.line, "swift: expected case or func in enum '%s'", en->name);
        }
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
}

static void sw_actor_discover_instances(SwiftParser *p) {
    if (p->actor_count == 0) return;
    p->lex.pos = 0;
    p->lex.line = 1;
    memset(&p->lex.t, 0, sizeof(p->lex.t));
    sw_next(&p->lex);
    while (p->lex.t.kind != SW_EOF) {
        if (p->lex.t.kind == SW_ID &&
            (!strcmp(p->lex.t.text, "enum") || !strcmp(p->lex.t.text, "struct") ||
             !strcmp(p->lex.t.text, "func") || !strcmp(p->lex.t.text, "class") ||
             !strcmp(p->lex.t.text, "protocol") || !strcmp(p->lex.t.text, "actor") ||
             !strcmp(p->lex.t.text, "extension"))) {
            sw_skip_definition(p);
            continue;
        }
        if (p->lex.t.kind == SW_ID) {
            SwActor *ac = sw_actor_find(p, p->lex.t.text);
            if (ac) {
                SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
                sw_next(&p->lex);
                if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
                    if (ac->ninstances == SW_MAX_ACTOR_INSTANCES)
                        cf_die(save.t.line,
                               "swift: actor '%s' can have at most %d instances in the S5c subset",
                               ac->name, SW_MAX_ACTOR_INSTANCES);
                    if (sw_actor_total_instances(p) == SW_MAX_ACTOR_TOTAL)
                        cf_die(save.t.line,
                               "swift: at most %d actor instances are supported in the S5c subset",
                               SW_MAX_ACTOR_TOTAL);
                    int id = ac->ninstances;
                    SwActorInstance *inst = &ac->inst[id];
                    memset(inst, 0, sizeof(*inst));
                    char gname[96];
                    snprintf(gname, sizeof(gname), "__cf_sw_actor_%s_%d", ac->name, id);
                    uint32_t size = (4u + SW_ACTOR_DEPTH) * 4u;
                    inst->mbox_off = sw_global_alloc(p, gname, size, 4,
                                                     (CType){.base = TY_U32});
                    ac->ninstances++;
                }
                p->lex.pos = save.pos;
                p->lex.line = save.line;
                p->lex.t = save.t;
                sw_next(&p->lex);
                continue;
            }
        }
        sw_next(&p->lex);
    }
}

static void sw_actor_send_reply(SwiftParser *p, uint16_t token,
                                 uint16_t value, int line) {
    sw_actor_send_word(p, sw_actor_reply_off(p), token, line);
    sw_actor_send_int(p, sw_actor_reply_off(p), value, line);
}

static int sw_actor_collect_instances(SwiftParser *p, SwActorInstance **insts) {
    int n = 0;
    for (int ai = 0; ai < p->actor_count; ai++) {
        SwActor *ac = &p->actors[ai];
        for (int k = 0; k < ac->ninstances; k++) {
            if (n == SW_MAX_ACTOR_TOTAL)
                cf_die(0, "swift: too many actor instances for the dispatcher");
            insts[n++] = &ac->inst[k];
        }
    }
    return n;
}

static void sw_actor_dispatch_begin(SwiftParser *p) {
    if (sw_actor_total_instances(p) == 0) return;
    SwActorInstance *insts[SW_MAX_ACTOR_TOTAL];
    int N = sw_actor_collect_instances(p, insts);
    IPCore *c = &g_cf.cores[p->actor_dispatch_core];
    cf_reset_core(c);
    snprintf(c->name, sizeof(c->name), "__actor_dispatch");
    c->is_defined = true;
    c->is_static = true;
    c->ret_type = (CType){.base = TY_I64};
    p->core = c;
    p->var_count = 0;
    p->cur_ret_type = 0;
    p->in_top_level = 0;
    p->in_actor_method = 0;
    c->start_node = g_cf.node_count;
    for (int ai = 0; ai < p->actor_count; ai++) {
        SwActor *ac = &p->actors[ai];
        for (int k = 0; k < ac->ninstances; k++) {
            SwActorInstance *inst = &ac->inst[k];
            for (int j = 0; j < ac->total_nvals; j++) {
                unsigned slot = sw_new_slot(c);
                inst->state_slots[j] = (int)slot;
                sw_write_slot(slot, sw_const(0));
            }
        }
    }
    unsigned cursor_slot = sw_new_slot(c);
    sw_write_slot(cursor_slot, sw_const(0));
    for (int ai = 0; ai < p->actor_count; ai++) {
        SwActor *ac = &p->actors[ai];
        for (int k = 0; k < ac->ninstances; k++) {
            SwActorInstance *inst = &ac->inst[k];
            inst->handler_label = cf_new_label(0);
            for (int id = 0; id <= ac->nmethods; id++)
                inst->method_labels[id] = cf_new_label(0);
        }
    }
    p->actor_loop_label = cf_new_label(0);
    p->actor_done_label = cf_new_label(0);
    uint32_t scan[SW_MAX_ACTOR_TOTAL];
    uint32_t grant[SW_MAX_ACTOR_TOTAL];
    for (int i = 0; i < N; i++) {
        scan[i] = cf_new_label(0);
        grant[i] = cf_new_label(0);
    }
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
            (int32_t)p->actor_loop_label);
    uint16_t cursor = sw_actor_norm(sw_read_slot(cursor_slot), 64, false);
    for (int s = 0; s < N; s++) {
        uint16_t cs = sw_const(s);
        cf_ir_set_node_bits(cs, 64, false);
        uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                               cursor, cs, WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)scan[s]);
    }
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
            (int32_t)p->actor_loop_label);
    for (int s = 0; s < N; s++) {
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)scan[s]);
        for (int t = 0; t < N; t++) {
            int idx = (s + t) % N;
            uint16_t args[1] = { sw_glob_addr(insts[idx]->mbox_off) };
            uint16_t ready = sw_cap_call(p, CF_RT_CAP_ACTOR_READY, args, 1, 0);
            uint16_t nz = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                  ready, sw_const(0), WIRE_NONE, 0);
            sw_node(OP_BRNZ, 0, 0, nz, WIRE_NONE, WIRE_NONE,
                    (int32_t)grant[idx]);
        }
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)p->actor_loop_label);
    }
    for (int i = 0; i < N; i++) {
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)grant[i]);
        sw_write_slot(cursor_slot, sw_const((i + 1) % N));
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)insts[i]->handler_label);
    }
}

static void sw_actor_emit_case(SwiftParser *p, SwActor *ac, SwActorInstance *inst,
                               int method_id, SwFunc *f, uint16_t token, int line) {
    IPCore *core = p->core;
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
            (int32_t)inst->method_labels[method_id]);
    unsigned saved_vars = p->var_count;
    int saved_ret = p->cur_ret_type;
    int saved_method = p->in_actor_method;
    unsigned saved_ret_slot = p->actor_ret_slot;
    uint32_t saved_ret_label = p->actor_ret_label;
    p->var_count = 0;
    p->cur_ret_type = f ? f->ret_type : 0;
    p->actor_ret_slot = sw_new_slot(core);
    sw_write_slot(p->actor_ret_slot, sw_const(0));
    p->actor_ret_label = cf_new_label(line);
    p->in_actor_method = 1;
    SwVar *selfv = &p->vars[p->var_count++];
    memset(selfv, 0, sizeof(*selfv));
    snprintf(selfv->name, sizeof(selfv->name), "self");
    selfv->type = ac->type_id;
    selfv->n = ac->total_nvals;
    for (int j = 0; j < ac->total_nvals; j++)
        selfv->slots[j] = (unsigned)inst->state_slots[j];
    int nparams = f ? f->nparams : 0;
    for (int i = 0; i < nparams; i++) {
        SwVar *v = &p->vars[p->var_count++];
        memset(v, 0, sizeof(*v));
        snprintf(v->name, sizeof(v->name), "%s", f->pnames[i]);
        v->type = f->ptypes[i];
        v->n = 1;
        v->slots[0] = sw_new_slot(core);
        uint16_t arg = sw_actor_recv_int(p, inst->mbox_off, line);
        sw_write_slot(v->slots[0], arg);
    }
    if (f) sw_block(p);
    sw_write_slot(p->actor_ret_slot, sw_const(0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
            (int32_t)p->actor_ret_label);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
            (int32_t)p->actor_ret_label);
    uint16_t result = sw_read_slot(p->actor_ret_slot);
    sw_actor_send_reply(p, token, result, line);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
            (int32_t)p->actor_loop_label);
    p->var_count = saved_vars;
    p->cur_ret_type = saved_ret;
    p->in_actor_method = saved_method;
    p->actor_ret_slot = saved_ret_slot;
    p->actor_ret_label = saved_ret_label;
}

static void sw_actor_dispatch_generate(SwiftParser *p) {
    if (sw_actor_total_instances(p) == 0) return;
    for (int ai = 0; ai < p->actor_count; ai++) {
        SwActor *ac = &p->actors[ai];
        for (int k = 0; k < ac->ninstances; k++) {
            SwActorInstance *inst = &ac->inst[k];
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                    (int32_t)inst->handler_label);
            uint16_t header = sw_actor_recv_word(p, inst->mbox_off, 0);
            uint16_t stop_cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                        header, sw_const(SW_ACTOR_STOP), WIRE_NONE, 0);
            sw_node(OP_BRNZ, 0, 0, stop_cmp, WIRE_NONE, WIRE_NONE,
                    (int32_t)p->actor_done_label);
            uint16_t token = sw_actor_recv_token(p, inst->mbox_off, 0);
            for (int id = 0; id <= ac->nmethods; id++) {
                uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                       header, sw_const(id), WIRE_NONE, 0);
                sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE,
                        (int32_t)inst->method_labels[id]);
            }
            sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                    (int32_t)p->actor_loop_label);
            if (ac->has_init) {
                SwFunc *init = &ac->init;
                p->lex.pos = init->body_pos;
                p->lex.line = init->body_line;
                p->lex.t = init->body_tok;
                sw_actor_emit_case(p, ac, inst, 0, init, token, init->body_line);
            } else {
                sw_actor_emit_case(p, ac, inst, 0, NULL, token, 0);
            }
            for (int mi = 0; mi < ac->nmethods; mi++) {
                SwFunc *m = &ac->methods[mi];
                p->lex.pos = m->body_pos;
                p->lex.line = m->body_line;
                p->lex.t = m->body_tok;
                sw_actor_emit_case(p, ac, inst, mi + 1, m, token, m->body_line);
            }
        }
    }
}

static void sw_actor_dispatch_end(SwiftParser *p) {
    if (sw_actor_total_instances(p) == 0) return;
    IPCore *c = &g_cf.cores[p->actor_dispatch_core];
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
            (int32_t)p->actor_done_label);
    sw_node(OP_RET, 0, 0, sw_const(0), WIRE_NONE, WIRE_NONE, 0);
    c->end_node = g_cf.node_count;
}

static void sw_actor_main_begin(SwiftParser *p) {
    if (sw_actor_total_instances(p) == 0) return;
    p->actor_token_slot = sw_new_slot(p->core);
    sw_write_slot(p->actor_token_slot, sw_const(0));
    p->pending_count = 0;
    for (int i = 0; i < SW_MAX_PENDING; i++) {
        p->pending_token_slot[i] = sw_new_slot(p->core);
        p->pending_ready_slot[i] = sw_new_slot(p->core);
        p->pending_result_slot[i] = sw_new_slot(p->core);
        sw_write_slot(p->pending_token_slot[i], sw_const(0));
        sw_write_slot(p->pending_ready_slot[i], sw_const(0));
        sw_write_slot(p->pending_result_slot[i], sw_const(0));
    }
    for (int ai = 0; ai < p->actor_count; ai++) {
        SwActor *ac = &p->actors[ai];
        for (int k = 0; k < ac->ninstances; k++) {
            uint16_t args[2] = { sw_glob_addr(ac->inst[k].mbox_off),
                                 sw_const(SW_ACTOR_DEPTH) };
            (void)sw_cap_call(p, CF_RT_CAP_ACTOR_INIT, args, 2, 0);
        }
    }
    uint16_t rargs[2] = { sw_glob_addr(sw_actor_reply_off(p)),
                          sw_const(SW_REPLY_DEPTH) };
    (void)sw_cap_call(p, CF_RT_CAP_ACTOR_INIT, rargs, 2, 0);
    if (!(g_cf.cli_flags & CLI_VERILOG)) {
        uint32_t tid = sw_actor_tid_off(p);
        uint16_t core_addr = sw_node(OP_CORE_ADDR, FLAG_PURE, 0,
                                     WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                     p->actor_dispatch_core);
        uint16_t args[4] = { sw_glob_addr(tid), sw_const(0), core_addr,
                             sw_const(0) };
        CType ptr = {.base = TY_VOID, .ptr_depth = 1};
        CType pts[4] = { ptr, ptr, ptr, ptr };
        (void)sw_extern_call(p, "pthread_create", (CType){.base = TY_I32},
                             args, 4, pts, 0);
    }
}

static void sw_actor_finish_pending(SwiftParser *p) {
    if (p->pending_count == 0) return;
    uint32_t again = cf_new_label(0);
    uint32_t done = cf_new_label(0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)again);
    uint16_t any = sw_const(0);
    for (int i = 0; i < p->pending_count; i++) {
        uint16_t tok = sw_read_slot(p->pending_token_slot[i]);
        uint16_t has_tok = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                   tok, sw_const(0), WIRE_NONE, 0);
        uint16_t ready = sw_read_slot(p->pending_ready_slot[i]);
        uint16_t not_ready = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                     ready, sw_const(0), WIRE_NONE, 0);
        uint16_t need = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0,
                                has_tok, not_ready, WIRE_NONE, 0);
        any = sw_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, any, need, WIRE_NONE, 0);
    }
    sw_node(OP_BRZ, 0, 0, any, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t tok = sw_actor_recv_token(p, sw_actor_reply_off(p), 0);
    uint16_t val = sw_actor_recv_int(p, sw_actor_reply_off(p), 0);
    sw_actor_store_reply(p, tok, val);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)again);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
}

static void sw_actor_main_end(SwiftParser *p) {
    if (sw_actor_total_instances(p) == 0) return;
    sw_actor_finish_pending(p);
    SwActorInstance *first = sw_actor_first_instance(p);
    sw_actor_send_word(p, first->mbox_off, sw_const(SW_ACTOR_STOP), 0);
    if (!(g_cf.cli_flags & CLI_VERILOG)) {
        uint32_t tid = sw_actor_tid_off(p);
        uint8_t aux = sw_mem_aux_i64();
        uint16_t tidv = sw_node(OP_MEM_LD, FLAG_PURE, aux, sw_glob_addr(tid),
                                WIRE_NONE, WIRE_NONE, 0);
        uint16_t args[2] = { tidv, sw_const(0) };
        CType pts[2] = { {.base = TY_U64}, {.base = TY_VOID, .ptr_depth = 1} };
        (void)sw_extern_call(p, "pthread_join", (CType){.base = TY_I32},
                             args, 2, pts, 0);
    }
}

void swift_compile_pipeline(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    SwiftParser p;
    memset(&p, 0, sizeof(p));
    p.generic_decl = -1;
    p.gen_active_generic = -1;
    p.generic_type_decl = -1;
    p.type_gen_active = -1;
    p.protocol_decl = -1;
    for (int i = 0; i < CF_RT_CAP_COUNT; i++) p.cap_cores[i] = -1;
    p.lex.src = source;
    p.lex.pos = 0;
    p.lex.line = 1;
    p.path = path;
    sw_next(&p.lex);

    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.diagnostic_file = path;

    /* Types 0 and 1 are Int and Bool. */
    p.types[SW_TYPE_INT] = (SwType){SW_T_INT, 0, 0};
    p.types[SW_TYPE_BOOL] = (SwType){SW_T_BOOL, 0, 0};
    p.types[SW_TYPE_STRING] = (SwType){SW_T_STRING, 0, 0};
    p.type_count = 3;

    p.main_core = g_cf.core_count++;
    IPCore *main = &g_cf.cores[p.main_core];
    cf_reset_core(main);
    strcpy(main->name, "main");
    main->is_defined = true;
    main->ret_type = (CType){.base = TY_I32};
    g_cf.main_core_id = (int32_t)p.main_core;

    /* Pass 1: collect type definitions and function signatures (allocating
     * core ids) without emitting code, so calls can refer forward/mutually. */
    while (p.lex.t.kind != SW_EOF) {
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "enum")) {
            sw_enum_def(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "struct")) {
            sw_struct_def(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "protocol")) {
            sw_protocol_def(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "extension")) {
            sw_extension_def(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "actor")) {
            sw_actor_def(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "class")) {
            sw_class_def(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "func")) {
            sw_declare_function(&p);
            continue;
        }
        sw_next(&p.lex);
    }

    sw_validate_all_conformers(&p);
    sw_actor_discover_instances(&p);
    if (sw_actor_total_instances(&p) > 0) {
        (void)sw_cap_core(&p, CF_RT_CAP_ACTOR_INIT);
        (void)sw_cap_core(&p, CF_RT_CAP_ACTOR_SEND);
        (void)sw_cap_core(&p, CF_RT_CAP_ACTOR_RECV);
        (void)sw_cap_core(&p, CF_RT_CAP_ACTOR_READY);
        sw_actor_dispatch_begin(&p);
        sw_actor_dispatch_generate(&p);
        sw_actor_dispatch_end(&p);
    }

    /* Pass 2a: emit every function body first, so each function core owns a
     * contiguous node range and forward top-level calls are valid. */
    p.lex.pos = 0;
    p.lex.line = 1;
    memset(&p.lex.t, 0, sizeof(p.lex.t));
    sw_next(&p.lex);
    p.var_count = 0;
    p.break_depth = 0;
    p.in_top_level = 0;
    while (p.lex.t.kind != SW_EOF) {
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "enum")) {
            if (sw_current_def_is_generic_type(&p)) {
                sw_skip_definition(&p);
                continue;
            }
            sw_enum_functions(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "struct")) {
            if (sw_current_def_is_generic_type(&p)) {
                sw_skip_definition(&p);
                continue;
            }
            sw_struct_functions(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "protocol")) {
            sw_skip_definition(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "extension")) {
            sw_extension_functions(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "actor")) {
            sw_skip_definition(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "class")) {
            if (sw_current_def_is_generic_type(&p)) {
                sw_skip_definition(&p);
                continue;
            }
            sw_class_functions(&p);
            continue;
        }
        if (p.lex.t.kind == SW_ID && !strcmp(p.lex.t.text, "func")) {
            sw_function(&p);
            continue;
        }
        sw_next(&p.lex);
    }

    /* Pass 2b: emit top-level statements into the main core, skipping all
     * definitions. */
    p.lex.pos = 0;
    p.lex.line = 1;
    memset(&p.lex.t, 0, sizeof(p.lex.t));
    sw_next(&p.lex);
    p.var_count = 0;
    p.ninout_count = 0;
    p.break_depth = 0;
    int main_started = 0;
    p.core = main;
    p.cur_ret_type = 0;
    p.in_top_level = 1;
    if (sw_actor_total_instances(&p) > 0) {
        main->start_node = g_cf.node_count;
        main_started = 1;
        sw_actor_main_begin(&p);
    }
    while (p.lex.t.kind != SW_EOF) {
        if (p.lex.t.kind == SW_ID &&
            (!strcmp(p.lex.t.text, "enum") || !strcmp(p.lex.t.text, "struct") ||
             !strcmp(p.lex.t.text, "func") || !strcmp(p.lex.t.text, "class") ||
             !strcmp(p.lex.t.text, "protocol") || !strcmp(p.lex.t.text, "actor") ||
             !strcmp(p.lex.t.text, "extension"))) {
            sw_skip_definition(&p);
            continue;
        }
        if (!main_started) {
            main->start_node = g_cf.node_count;
            main_started = 1;
        }
        p.core = main;
        p.cur_ret_type = 0;
        sw_stmt(&p);
    }
    p.core = main;
    if (sw_actor_total_instances(&p) > 0) {
        sw_actor_main_end(&p);
    }
    p.in_top_level = 0;
    if (!main_started) main->start_node = g_cf.node_count;
    uint16_t zero = sw_const(0);
    p.core = main;
    sw_node(OP_RET, 0, 0, zero, WIRE_NONE, WIRE_NONE, 0);
    main->end_node = g_cf.node_count;

    /* S8a/S8b/S8c: emit requested generic instances and generic-type instance
     * methods. Emitting a body can request more instances/types, so iterate
     * until no new work remains. */
    int progress;
    do {
        progress = sw_emit_generic_type_pending(&p);
        for (int i = 0; i < p.gen_inst_count; i++) {
            if (p.gen_inst_emitted[i]) continue;
            p.gen_inst_emitted[i] = 1;
            sw_emit_generic_instance(&p, i);
            progress = 1;
        }
    } while (progress);
    sw_validate_all_conformers(&p);

    int64_t parsed = cf_now_ns();
    cf_codegen(start, parsed, cf_now_ns());
}
