/* ============================================================================
 * CFabric — Synthesizable C99 Type System & FPGA HLS Netlist Synthesizer
 * Lowers g_cf.tokens[] -> flat 16-byte Circuit Netlist in g_cf.nodes[].
 * Features:
 *   - Full C99 scalar types (i8..u64, f32, f64, bool, void), pointers, arrays
 *   - struct layout & alignment, enum constants, typedef table
 *   - Automatic addr_taken prescan: non-escaped locals -> pinned Flip-Flops;
 *     &local, local arrays, and structs -> aligned stack-frame memory
 *   - Straight-line SSA wire tracking & automatic branchless OP_MUX synthesis
 *   - Tail-call optimization (OP_CORE_TAIL), libc FFI (OP_EXTERN_CALL),
 *     hardware math (sqrt/fabs/floor/abs) & bare-metal MMIO intrinsics
 * ============================================================================ */
#include <stdarg.h>
#include "cf_str.h"
#include "policy.h"
#include "c_synth_internal.h"
#ifndef CF_EMBED
#include "frontend/analysis.h"
#endif
#include "c_preprocess.h"
#include "c_extended.h"
#include "c_virtual_decls.h"
#include "rt_caps.h"
#include "rt_core.h"

#include <ctype.h>
#include "memory_effects.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Synthesizer Static Tables (Zero Malloc)
 * ============================================================================ */
typedef struct {
    CType    type;
    uint32_t stack_off;    /* Stack offset in local_mem (if on_stack) */
    uint16_t slot;         /* Flip-Flop slot (if !on_stack && global_idx < 0) */
    int16_t  global_idx;   /* >= 0 if static local lowered to GlobalVar, else -1 */
    int16_t  asm_reg;      /* register asm("...") physical register, or -1 */
    uint8_t  on_stack;     /* 1 if &local taken, local array, or struct */
    uint8_t  is_vla;       /* 1 for `T a[n]`: the slot holds a run-time pointer */
    uint32_t cleanup_fn;   /* __cleanup__(fn): string-pool offset + 1, or 0 */
} LocalVar;

typedef struct {
    CfStr    name;
    uint32_t lbl_id;
    uint32_t def_node;  /* definition node index + 1 */
    bool     address_taken;
    uint32_t scope;     /* 0 = function scope; else __label__ block scope id */
} UserLabel;

enum ObjectBodyKind { OBJECT_BODY_WORKER, OBJECT_BODY_STATIC, OBJECT_BODY_BARRIER, OBJECT_BODY_UNSAFE };

typedef struct {
    uint32_t core_id;
    uint32_t body_tok;     /* Token index of '{' */
    uint32_t body_end;
    uint32_t param_scope;  /* tags declared in the parameter list */
    bool     reachable;
    uint8_t  object_kind;
    size_t   ir_offset;
    uint32_t ir_count;
} FuncBodyInfo;

typedef struct {
    uint16_t wire;
    CType    type;
} ExprVal;

enum LValKind { LV_NONE = 0, LV_FLOP, LV_MEM, LV_BITFIELD, LV_REGASM };

typedef struct {
    int      kind;
    int      slot;         /* LV_FLOP: local slot; LV_BITFIELD: width << 3 | shift */
    uint16_t addr_wire;    /* LV_MEM: base address wire */
    uint16_t idx_wire;     /* LV_MEM: optional index wire or WIRE_NONE */
    int32_t  offset;       /* LV_MEM: constant byte offset */
    uint8_t  scale;        /* LV_MEM: 0..3 shift on idx_wire */
    CType    type;
} LVal;

static uint32_t     s_enum_count;
static CF_SCRATCH(FuncBodyInfo, s_func_bodies, MAX_CORES);
static uint32_t     s_func_body_count;
static uint32_t     s_func_body_gen; /* bumped by reset_synthesis */
/* core_id -> first body index, rebuilt lazily (see func_body_for_core). */
static int32_t     *s_func_body_index;
static uint32_t     s_func_body_index_cap;
static uint32_t     s_func_body_index_gen;
static uint32_t     s_func_body_index_count;
static Node        *s_object_ir;
static size_t       s_object_ir_used, s_object_ir_capacity;
static uint32_t     s_object_ir_next, s_object_ir_limit;
static uint32_t     s_object_batches_loaded;
static bool         s_check_span_declarations, s_object_span_mutates_decls;
static bool         s_check_overflow;
static bool         s_generated_source;

/* Per-function synthesis state */
uint32_t cf_token_pos;
static int      s_cur_core_id;
static IPCore  *s_cur_core;
/* True while synthesizing a body that compact_object will discard (an
 * unreferenced definition).  Inline asm that cannot be encoded in this
 * target is tolerated there: GCC never emits such bodies, and headers carry
 * generic helpers whose asm is specific to another bitness. */
bool cf_synth_body_pruned;
/* Stack-resident bindings do not consume Flip-Flop slots. Keep stable
 * addresses for the local table while nested initializer expressions parse. */
/* Must cover MAX_LOCALS: push_local() admits up to MAX_LOCALS bindings in a
 * normal build, and the binding tables below are indexed by that count. */
#define MAX_LOCAL_BINDINGS (MAX_LOCALS > 8192u ? (uint32_t)MAX_LOCALS : 8192u)
#define LOCAL_BUCKETS (2u * MAX_LOCAL_BINDINGS)
static uint16_t s_local_heads[LOCAL_BUCKETS]; /* binding index plus one */
static uint16_t s_local_chain[MAX_LOCAL_BINDINGS];
static uint16_t s_local_buckets[MAX_LOCAL_BINDINGS];
static uint32_t s_indexed_locals;
static CF_SCRATCH(CfStr, s_local_names, MAX_LOCAL_BINDINGS);
static CF_SCRATCH(LocalVar, s_locals, MAX_LOCAL_BINDINGS);
/* Scope id for each binding, so a redeclaration can be told apart from a legal
 * shadowing declaration in an inner block. */
static uint32_t s_local_scope[MAX_LOCAL_BINDINGS];
static uint32_t s_local_count;
static uint32_t s_scope_next;
static uint32_t s_scope_current;
static CF_SCRATCH(CfStr, s_escaped_names, MAX_LOCAL_BINDINGS);
/* Reuse the table between bodies without clearing every bucket on small C. */
#define ESCAPED_BUCKETS (2u * MAX_LOCAL_BINDINGS)
static uint16_t s_escaped_index[ESCAPED_BUCKETS];
static uint16_t s_escaped_buckets[MAX_LOCAL_BINDINGS];
static uint32_t s_escaped_count;

/* Straight-line SSA wire cache for Flip-Flops */
static uint16_t s_var_wire[MAX_LOCALS];
static uint8_t  s_var_dirty[MAX_LOCALS];

/* Copies of the cache taken by the speculative parses in progress, innermost
 * last.  Those parses nest, so the copies are kept off the stack. */
typedef struct {
    uint16_t wire[MAX_LOCALS];
    uint8_t  dirty[MAX_LOCALS];
    uint32_t used; /* live slots at save time: only [0,used) is copied */
} VarSnapshot;

static VarSnapshot *s_var_snapshots;
static uint32_t s_var_snapshot_count, s_var_snapshot_capacity;

static uint32_t save_var_cache(void) {
    if (s_var_snapshot_count == s_var_snapshot_capacity) {
        uint32_t capacity = s_var_snapshot_capacity ? 2 * s_var_snapshot_capacity : 16;
        VarSnapshot *snapshots = realloc(s_var_snapshots, (size_t)capacity * sizeof(*snapshots));
        if (!snapshots) cf_die(0, "cannot save variable state");
        s_var_snapshots = snapshots;
        s_var_snapshot_capacity = capacity;
    }
    VarSnapshot *snapshot = &s_var_snapshots[s_var_snapshot_count];
    /* Live slots are exactly [0, s_cur_core->num_locals): slot allocation
     * bumps num_locals, and every rollback site truncates num_locals back
     * to its saved value alongside restore_var_cache.  Copying all
     * MAX_LOCALS entries (48 KiB) per speculative parse dominated synth
     * on large functions; the used prefix is typically a few hundred. */
    uint32_t used = s_cur_core ? (uint32_t)s_cur_core->num_locals : MAX_LOCALS;
    if (used > MAX_LOCALS) used = MAX_LOCALS;
    snapshot->used = used;
    memcpy(snapshot->wire, s_var_wire, used * sizeof(snapshot->wire[0]));
    memcpy(snapshot->dirty, s_var_dirty, used * sizeof(snapshot->dirty[0]));
    return s_var_snapshot_count++;
}

static void restore_var_cache(uint32_t index) {
    uint32_t used = s_var_snapshots[index].used;
    memcpy(s_var_wire, s_var_snapshots[index].wire, used * sizeof(s_var_wire[0]));
    memcpy(s_var_dirty, s_var_snapshots[index].dirty, used * sizeof(s_var_dirty[0]));
    s_var_snapshot_count = index;
}

/* Loop / switch break & continue stacks */
static uint32_t s_break_lbl[32];
static uint32_t s_cont_lbl[32];
static uint8_t  s_loop_is_switch[32];
static uint16_t s_loop_local_base[32];
static int      s_loop_sp;
static int      s_if_arm_depth;
static int      s_if_body_depth; /* pure-cache: arm bodies only, not conditions */

typedef struct {
    uint32_t token, statement, label;
} SwitchLabel;

typedef struct {
    uint32_t next, end;
    int loop_sp_at;    /* s_loop_sp when the switch was entered */
    int if_depth_at;   /* s_if_arm_depth when the switch was entered */
} SwitchBody;

static CF_SCRATCH(SwitchLabel, s_switch_labels, MAX_LABELS);
static uint32_t s_switch_label_count;
static SwitchBody *s_switch_body;

/* Binary-search dispatch for `switch`. The pre-scan collects case intervals;
 * when they are pairwise disjoint and few enough, a decision tree replaces the
 * linear compare chain: O(log n) compares executed instead of O(n). Case
 * constants are stored as *comparison keys* -- the 64-bit value the emitted
 * OP_CMP against the (coerced) switch value actually sees -- so sorting,
 * splitting and emitting all use one representation. */
#define CF_SWITCH_MAX_TREE_CASES 4096

typedef struct {
    uint64_t lo, hi;    /* inclusive interval in key space */
    uint32_t seq;       /* source order, for a stable sort */
    uint32_t label;
} SwitchCase;

static CF_SCRATCH(SwitchCase, s_switch_cases, CF_SWITCH_MAX_TREE_CASES);
static CF_SCRATCH(SwitchCase, s_switch_sorted, CF_SWITCH_MAX_TREE_CASES);

/* Per-function user goto labels.  s_user_lbl_base is the first index visible
 * to get_or_alloc_user_label: synth-inlining raises it past the caller's
 * labels so a callee label with the same name gets its own entry. */
static UserLabel *s_user_lbls;
static uint32_t  s_user_lbl_capacity;
static uint32_t  s_user_lbl_count;
static uint32_t  s_user_lbl_base;
static uint32_t  s_user_lbl_highwater;
static uint32_t  s_static_local_seq;

static CF_SCRATCH(uint16_t, s_static_literals, MAX_GLOBALS);
static uint32_t s_static_literal_count;

/* ============================================================================
 * Token & Type Utilities
 * ============================================================================ */
static uint8_t type_to_mem_kind(CType t) {
    if (t.ptr_depth > 0) {
        if (cf_target_int16()) return MEM_U16;
        return cf_target_ilp32() ? MEM_U32 : MEM_I64;
    }
    switch (t.base) {
    case TY_BOOL: case TY_U8: return MEM_U8;
    case TY_I8:   return MEM_I8;
    case TY_I16:  return MEM_I16;
    case TY_U16:  return MEM_U16;
    case TY_I32:  return MEM_I32;
    case TY_U32:  return MEM_U32;
    case TY_I64:  case TY_U64: return MEM_I64;
    case TY_F32:  return MEM_F32;
    case TY_F64:  return MEM_F64;
    default:      return MEM_I64;
    }
}

static uint8_t type_wire_flags(CType t) {
    if (ty_is_f32(t))   return FLAG_FLOAT | FLAG_F32;
    if (ty_is_float(t)) return FLAG_FLOAT;
    return 0;
}

static uint8_t size_to_scale(uint32_t sz) {
    if (sz == 1) return 0;
    if (sz == 2) return 1;
    if (sz == 4) return 2;
    if (sz == 8) return 3;
    return 0xFF;
}

/* Names live in pp_buf, static literals, or stable metadata for this TU.
 * Buckets list entries newest first. The last match preserves the first
 * declaration when a name occurs twice (as with some enum constants).
 */
#define SYM_HASH_BUCKETS 4096

typedef struct {
    CfStr name;
    uint32_t next;
    uint32_t scope;   /* block scope id; 0 = file scope */
} SymEntry;

typedef struct {
    uint32_t head[SYM_HASH_BUCKETS]; /* entry index + 1, or zero */
    uint16_t occupied[SYM_HASH_BUCKETS];
    SymEntry *entries;
    size_t capacity;
} SymIndex;

static CF_SCRATCH(SymIndex, s_symbols, SYM_COUNT);
static uint16_t s_symbol_occupied_counts[SYM_COUNT];
static int64_t *s_enum_values;

/* Block-scope chain for typedefs, struct/union tags and enum constants.
 * 0 is file scope; entering a block allocates a new id whose parent is the
 * current scope.  A symbol is visible when its scope is on this chain. */
static uint32_t *s_scope_parent;
static uint32_t s_scope_count;
static uint32_t s_scope_capacity;
static uint32_t s_current_scope;
static uint32_t s_parameter_scope;

static int find_symbol_in_bucket(SymKind kind, CfStr name, uint32_t bucket);

static void sym_index_clear_all(void) {
    for (int i = 0; i < SYM_COUNT; i++) {
        SymIndex *ix = &s_symbols[i];
        for (uint16_t j = 0; j < s_symbol_occupied_counts[i]; j++)
            ix->head[ix->occupied[j]] = 0;
        s_symbol_occupied_counts[i] = 0;
    }
}

static void sym_index_add(SymKind kind, uint32_t id, CfStr name) {
    SymIndex *ix = &s_symbols[kind];
    if (id >= ix->capacity) {
        if (id >= INT32_MAX) cf_die(0, "symbol index overflow");
        size_t capacity = ix->capacity ? ix->capacity * 2 : 128;
        while (capacity <= id) capacity *= 2;
        if (capacity > SIZE_MAX / sizeof(*ix->entries)) cf_die(0, "symbol index overflow");
        SymEntry *entries = realloc(ix->entries, capacity * sizeof(*entries));
        if (!entries) cf_die(0, "cannot grow symbol index");
        ix->entries = entries;
        if (kind == SYM_ENUM) {
            int64_t *values = realloc(s_enum_values, capacity * sizeof(*values));
            if (!values) cf_die(0, "cannot save enum values");
            s_enum_values = values;
        }
        ix->capacity = capacity;
    }
    uint32_t b = cf_str_hash(name) & (SYM_HASH_BUCKETS - 1);
    if (!ix->head[b]) ix->occupied[s_symbol_occupied_counts[kind]++] = (uint16_t)b;
    SymEntry *entry = &ix->entries[id];
    *entry = (SymEntry){.name = name, .next = ix->head[b], .scope = s_current_scope};
    ix->head[b] = id + 1;
}

void cf_synth_add_symbol(SymKind kind, uint32_t id, CfStr name) {
    sym_index_add(kind, id, name);
}

uint32_t cf_synth_scope_enter(void) {
    uint32_t saved = s_current_scope;
    uint32_t id = s_scope_count + 1;
    if (id >= s_scope_capacity) {
        uint32_t capacity = s_scope_capacity ? s_scope_capacity * 2 : 64;
        while (capacity <= id) capacity *= 2;
        uint32_t *parent = realloc(s_scope_parent, capacity * sizeof(*parent));
        if (!parent) cf_die(0, "cannot grow scope table");
        s_scope_parent = parent;
        s_scope_capacity = capacity;
    }
    s_scope_parent[id] = saved;
    s_scope_count = id;
    s_current_scope = id;
    return saved;
}

void cf_synth_scope_leave(uint32_t saved) {
    s_current_scope = saved;
}

bool cf_synth_in_block_scope(void) {
    return s_current_scope != 0;
}

uint32_t cf_synth_scope_current(void) {
    return s_current_scope;
}

void cf_synth_parameter_scope_set(uint32_t scope) {
    s_parameter_scope = scope;
}

uint32_t cf_synth_parameter_scope(void) {
    return s_parameter_scope;
}

/* Visibility is the ancestor chain of the current block, not a numeric
 * comparison: a symbol from a closed block must stay hidden even after later
 * file-scope declarations have taken higher ids. */
static bool symbol_scope_visible(uint32_t scope) {
    if (!scope) return true;
    for (uint32_t s = s_current_scope; s; s = s_scope_parent[s])
        if (s == scope) return true;
    return false;
}

static bool symbol_kind_is_scoped(SymKind kind) {
    return kind == SYM_TYPEDEF || kind == SYM_STRUCT || kind == SYM_ENUM || kind == SYM_ENUM_TAG;
}

void cf_synth_add_enum(CfStr name, int64_t value) {
    /* File-scope duplicate enumerators keep their first value, as before.
     * A block-scope declaration shadows instead. */
    if (s_current_scope == 0 &&
        find_symbol_in_bucket(SYM_ENUM, name, cf_str_hash(name) & (SYM_HASH_BUCKETS - 1)) >= 0)
        return;
    sym_index_add(SYM_ENUM, s_enum_count, name);
    s_enum_values[s_enum_count++] = value;
}

uint32_t cf_synth_enum_mark(void) {
    return s_enum_count;
}

bool cf_synth_enum_defined_since(uint32_t mark, CfStr name) {
    const SymIndex *ix = &s_symbols[SYM_ENUM];
    for (uint32_t id = mark; id < s_enum_count; id++)
        if (cf_str_eq(ix->entries[id].name, name)) return true;
    return false;
}

static int find_symbol_in_bucket(SymKind kind, CfStr name, uint32_t bucket) {
    const SymIndex *ix = &s_symbols[kind];
    bool scoped = symbol_kind_is_scoped(kind);
    int found = -1;
    for (uint32_t e = ix->head[bucket]; e; e = ix->entries[e - 1].next) {
        if (!cf_str_eq(ix->entries[e - 1].name, name)) continue;
        if (scoped) {
            /* Newest visible declaration wins (block shadowing). */
            if (symbol_scope_visible(ix->entries[e - 1].scope)) return (int)(e - 1);
        } else {
            /* Preserve the historical first-declaration behaviour. */
            found = (int)(e - 1);
        }
    }
    if (kind == SYM_GLOBAL && found >= 0) return (int)cf_global_definition((uint32_t)found);
    return found;
}

int cf_synth_find_symbol(SymKind kind, CfStr name) {
    return find_symbol_in_bucket(kind, name, cf_str_hash(name) & (SYM_HASH_BUCKETS - 1));
}

bool cf_synth_symbol_in_current_scope(SymKind kind, CfStr name) {
    int id = cf_synth_find_symbol(kind, name);
    return id >= 0 && s_symbols[kind].entries[id].scope == s_current_scope;
}

static CfStr symbol_name(SymKind kind, uint32_t id) {
    return s_symbols[kind].entries[id].name;
}

typedef struct {
    const StructField *field;
    uint32_t offset;
    uint16_t index;
} RecordMember;

static RecordMember find_field(const StructDef *sd, CfStr name) {
    CF_CHECK_STACK();
    for (uint16_t i = 0; i < sd->num_fields; i++) {
        const StructField *field = &sd->fields[i];
        if (cf_str_eq(field->name, name)) return (RecordMember){field, field->offset, i};
        if (is_anonymous_member(field)) {
            RecordMember child = find_field(type_record(field->type), name);
            if (child.field) return (RecordMember){child.field, field->offset + child.offset, i};
        }
    }
    return (RecordMember){0};
}

static RecordMember require_field(const StructDef *sd, CfStr name) {
    RecordMember member = find_field(sd, name);
    if (!member.field)
        cf_die((int)cur_line(), "struct/union '%s' has no field '%.*s'", sd->name, CF_STR_FMT(name));
    return member;
}

/* Block exit and speculative parsing can rewind s_local_count. Synchronize
 * the index before a lookup or before reusing a rewound binding slot. */
static void sync_local_index(uint32_t count) {
    while (s_indexed_locals > count) {
        uint32_t index = --s_indexed_locals;
        s_local_heads[s_local_buckets[index]] = s_local_chain[index];
    }
    while (s_indexed_locals < count) {
        uint32_t index = s_indexed_locals++;
        uint32_t bucket = cf_str_hash(s_local_names[index]) & (LOCAL_BUCKETS - 1);
        s_local_buckets[index] = (uint16_t)bucket;
        s_local_chain[index] = s_local_heads[bucket];
        s_local_heads[bucket] = (uint16_t)(index + 1);
    }
}

static LocalVar *push_local(CfStr name) {
    unsigned limit = g_cf.allow_buffer_growth ? MAX_LOCAL_BINDINGS : MAX_LOCALS;
    if (s_local_count >= limit) cf_die((int)cur_line(), "too many local variables");
    if (s_indexed_locals > s_local_count) sync_local_index(s_local_count);
    uint32_t id = s_local_count++;
    s_local_names[id] = name;
    s_local_scope[id] = s_scope_current;
    s_locals[id].asm_reg = -1;
    s_locals[id].global_idx = -1;
    s_locals[id].cleanup_fn = 0;
    return &s_locals[id];
}

/* A declaration is a redefinition only when the visible binding of that name
 * lives in the current block.  Bindings from an enclosing block may be
 * shadowed (C99 6.2.1). */
static bool local_redefined_in_scope(CfStr name) {
    int li = cf_synth_find_local(name);
    return li >= 0 && s_local_scope[li] == s_scope_current;
}

int cf_synth_find_local(CfStr name) {
    if (s_local_count >= 16) {
        if (s_indexed_locals != s_local_count) sync_local_index(s_local_count);
        uint32_t bucket = cf_str_hash(name) & (LOCAL_BUCKETS - 1);
        for (uint16_t entry = s_local_heads[bucket]; entry; entry = s_local_chain[entry - 1])
            if (cf_str_eq(s_local_names[entry - 1], name)) return entry - 1;
    } else {
        for (uint32_t i = s_local_count; i; i--)
            if (cf_str_eq(s_local_names[i - 1], name)) return (int)i - 1;
    }
    return -1;
}

static uint32_t escaped_name_bucket(CfStr name) {
    uint32_t bucket = cf_str_hash(name) & (ESCAPED_BUCKETS - 1);
    while (s_escaped_index[bucket] &&
           !cf_str_eq(s_escaped_names[s_escaped_index[bucket] - 1], name))
        bucket = (bucket + 1) & (ESCAPED_BUCKETS - 1);
    return bucket;
}

static bool is_escaped_name(CfStr name) {
    /* Conservatively keep locals on the stack if the prescan fills its table. */
    return s_escaped_count == MAX_LOCAL_BINDINGS ||
           (s_escaped_count && s_escaped_index[escaped_name_bucket(name)] != 0);
}

static void record_escaped_name(CfStr name) {
    if (s_escaped_count == MAX_LOCAL_BINDINGS) return;
    uint32_t bucket = escaped_name_bucket(name);
    if (s_escaped_index[bucket]) return;
    s_escaped_names[s_escaped_count] = name;
    s_escaped_buckets[s_escaped_count] = (uint16_t)bucket;
    s_escaped_index[bucket] = (uint16_t)(++s_escaped_count);
}

static void reset_escaped_names(void) {
    for (uint32_t i = 0; i < s_escaped_count; i++)
        s_escaped_index[s_escaped_buckets[i]] = 0;
    s_escaped_count = 0;
}

/* ============================================================================
 * Netlist Node Emission Helpers
 * ============================================================================ */
/* CSE cache for pure, zero-argument, always_inline expansions (GCC
 * semantics for __attribute__((pure))): the first expansion's result
 * flop slot is reused by later expansions in the same caller core when
 * the reuse is provably the same value:
 *  - no potentially-aliasing store, call, or asm chunk was emitted
 *    since (stack-local stores exempt: they cannot alias the globals a
 *    zero-argument pure function reads, and are ubiquitous in inline
 *    prologues),
 *  - the control nesting (loop/if-arm depth) matches, so a structured
 *    branch cannot have skipped the first evaluation, and
 *  - no label emitted since was targeted by a jump emitted before the
 *    first evaluation (a goto path that bypasses it).
 * This is what lets `if (!pure_fn()) ... pure_fn() ? call : ...`
 * collapse the way GCC's pure-call CSE does. */
typedef struct {
    uint32_t core_id;
    int32_t  callee_id;
    uint16_t slot;
    uint32_t populate_node;
    uint32_t store_epoch;
    uint32_t stmt_seq;
    uint32_t stmt_start;
    int      loop_sp;
    int      if_depth;
    bool     valid;
} CfPureCallCache;
static CfPureCallCache s_pure_call_cache[48];
static uint32_t s_pure_store_epoch = 1;
/* Statement sequence at the top synth level: a cached evaluation is
 * only reused within the same top-level statement (expansions at
 * s_inline_depth > 0 do not advance it), so condition subexpressions
 * share fate while separate statements never reuse. */
static uint32_t s_pure_stmt_seq = 1;
static uint32_t s_pure_stmt_start = 0;
/* Node index at which each label was first targeted by an emitted jump
 * (0 = never; node indices start above 0 for any real jump target). */
static uint32_t s_pure_targeted_at[MAX_LABELS];

static bool cf_pure_addr_is_stack(uint16_t w, int depth) {
    if (w == WIRE_NONE || depth > 4) return false;
    for (uint32_t steps = 0; w != WIRE_NONE && w < g_cf.node_count &&
                                g_cf.nodes[w].op == OP_COPY; ) {
        if (++steps > g_cf.node_count) return false;
        w = g_cf.nodes[w].in0;
    }
    if (w >= g_cf.node_count) return false;
    const Node *n = &g_cf.nodes[w];
    if (n->op == OP_STACK_ADDR) return true;
    if (n->op == OP_ADD) return cf_pure_addr_is_stack(n->in0, depth + 1);
    return false;
}

static void cf_pure_call_note_op(uint8_t op, uint16_t in0, int32_t imm) {
    switch (op) {
    case OP_JMP: case OP_BRZ: case OP_BRNZ:
    case OP_BR_CMP: case OP_BR_CMP_IMM: case OP_BR_FCMP:
        if (imm >= 0 && imm < MAX_LABELS && !s_pure_targeted_at[imm]) {
            s_pure_targeted_at[imm] = g_cf.node_count + 1;
        }
        return;
    case OP_MEM_ST: case OP_VSTORE:
        if (!cf_pure_addr_is_stack(in0, 0)) s_pure_store_epoch++;
        return;
    case OP_EXTERN_CALL: case OP_CORE_CALL: case OP_CORE_TAIL:
    case OP_CALL_IND: case OP_COMPILER_BARRIER:
    case OP_POKE8: case OP_POKE32: case OP_POKE64:
    case OP_ASM_BYTES: case OP_ASM_SECTION_DATA: case OP_ASM_FIXED:
    case OP_X86_ASM_STAGE: case OP_X86_ASM_STORE:
        s_pure_store_epoch++;
        return;
    case OP_FFLOP_WR:
        for (uint32_t i = 0; i < sizeof(s_pure_call_cache) / sizeof(s_pure_call_cache[0]); i++) {
            CfPureCallCache *e = &s_pure_call_cache[i];
            if (e->valid && s_cur_core_id >= 0 &&
                e->core_id == (uint32_t)s_cur_core_id && e->slot == (uint16_t)imm)
                e->valid = false;
        }
        return;
    default:
        if (cf_op_is_atomic(op)) s_pure_store_epoch++;
        return;
    }
}

static bool cf_pure_call_cache_lookup(int32_t callee_id, uint16_t *slot) {
    if (s_cur_core_id < 0) return false;
    for (uint32_t i = 0; i < sizeof(s_pure_call_cache) / sizeof(s_pure_call_cache[0]); i++) {
        CfPureCallCache *e = &s_pure_call_cache[i];
        if (!e->valid || e->callee_id != callee_id ||
            e->core_id != (uint32_t)s_cur_core_id) continue;
        if (e->store_epoch != s_pure_store_epoch) continue;
        if (e->stmt_seq != s_pure_stmt_seq) continue;
        if (e->loop_sp != s_loop_sp || e->if_depth != s_if_body_depth) continue;
        bool bypass = false;
        for (uint32_t ni = e->populate_node; ni < g_cf.node_count && !bypass; ni++) {
            const Node *n = &g_cf.nodes[ni];
            if (n->op == OP_LABEL && n->imm >= 0 && n->imm < MAX_LABELS &&
                s_pure_targeted_at[n->imm] != 0 &&
                s_pure_targeted_at[n->imm] >= e->stmt_start &&
                s_pure_targeted_at[n->imm] < e->populate_node)
                bypass = true;
        }
        if (bypass) continue;
        *slot = e->slot;
        return true;
    }
    return false;
}

static void cf_pure_call_cache_store(int32_t callee_id, uint16_t slot) {
    if (s_cur_core_id < 0) return;
    /* Prefer replacing the existing entry for this (core, callee) so
     * no stale second entry shadows the fresh one at lookup. */
    CfPureCallCache *victim = NULL;
    for (uint32_t i = 0; i < sizeof(s_pure_call_cache) / sizeof(s_pure_call_cache[0]) && !victim; i++) {
        CfPureCallCache *e = &s_pure_call_cache[i];
        if (e->valid && e->core_id == (uint32_t)s_cur_core_id && e->callee_id == callee_id)
            victim = e;
    }
    for (uint32_t i = 0; i < sizeof(s_pure_call_cache) / sizeof(s_pure_call_cache[0]) && !victim; i++) {
        CfPureCallCache *e = &s_pure_call_cache[i];
        if (!e->valid) victim = e;
    }
    if (!victim) {
        static uint32_t rr = 0;
        victim = &s_pure_call_cache[rr++ % (sizeof(s_pure_call_cache) / sizeof(s_pure_call_cache[0]))];
    }
    *victim = (CfPureCallCache){(uint32_t)s_cur_core_id, callee_id, slot,
                                g_cf.node_count, s_pure_store_epoch,
                                s_pure_stmt_seq, s_pure_stmt_start,
                                s_loop_sp, s_if_body_depth, true};
}

static uint16_t emit_node(uint8_t op, uint8_t flags, uint8_t aux,
                          uint16_t in0, uint16_t in1, uint16_t in2, int32_t imm) {
    cf_pure_call_note_op(op, in0, imm);
    if (g_cf.node_count >= MAX_NODES) {
        cf_die((int)cur_line(), "netlist node overflow (max %d) in %s", MAX_NODES, s_cur_core ? s_cur_core->name : "unknown");
    }
    return cf_ir_append(op, flags, aux, in0, in1, in2, imm);
}

static void c_type_hls_info(CType t, uint8_t *bits, bool *is_unsigned) {
    *is_unsigned = false;
    if (t.ptr_depth > 0 || t.is_array) { *bits = 64; *is_unsigned = true; return; }
    switch (t.base) {
    case TY_BOOL: *bits = 1;  *is_unsigned = true;  break;
    case TY_I8:   *bits = 8;  *is_unsigned = false; break;
    case TY_U8:   *bits = 8;  *is_unsigned = true;  break;
    case TY_I16:  *bits = 16; *is_unsigned = false; break;
    case TY_U16:  *bits = 16; *is_unsigned = true;  break;
    case TY_I32:  *bits = 32; *is_unsigned = false; break;
    case TY_U32:  *bits = 32; *is_unsigned = true;  break;
    case TY_I64:  *bits = 64; *is_unsigned = false; break;
    case TY_U64:  *bits = 64; *is_unsigned = true;  break;
    case TY_F32:  *bits = 32; *is_unsigned = false; break;
    case TY_F64:  *bits = 64; *is_unsigned = false; break;
    default:      *bits = 64; *is_unsigned = false; break;
    }
}

static inline void set_node_hls_type(uint16_t w, CType t) {
    if (!(g_cf.cli_flags & CLI_VERILOG)) return;
    uint8_t bits = 64;
    bool uns = false;
    c_type_hls_info(t, &bits, &uns);
    cf_ir_set_node_bits(w, bits, uns);
}

static uint16_t emit_const_int(int64_t val) {
    uint8_t fl = FLAG_PURE | (val >= 0 ? FLAG_NONNEG : 0);
    return emit_node(OP_CONST, fl, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(val));
}

static uint16_t emit_const_f64(int64_t bits) {
    return emit_node(OP_CONST, FLAG_PURE | FLAG_FLOAT, 0,
                     WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(bits));
}

static uint16_t emit_const_f32(float f) {
    uint32_t bits = 0;
    memcpy(&bits, &f, 4);
    return emit_node(OP_CONST, FLAG_PURE | FLAG_FLOAT | FLAG_F32, 0,
                     WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const((int64_t)(uint64_t)bits));
}

/* --- Complex values -------------------------------------------------------
 * A `_Complex` object is a two-field record (real part first), so its value is
 * the object's address, exactly like a struct rvalue.  Loading a part yields
 * an ordinary scalar; building a value stores both parts into a frame temp.
 * The real/imaginary field offsets follow C99 6.2.5p13. */
static uint32_t reserve_local_storage(CType type, uint8_t requested);
static uint16_t coerce_wire(uint16_t w, CType from, CType to);

static uint16_t complex_zero(CType elem) {
    if (ty_is_quad(elem)) {
        uint32_t off = reserve_local_storage(elem, 0);
        uint16_t addr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                  WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
        uint16_t zero = emit_const_int(0);
        emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), addr, WIRE_NONE, zero, 0);
        emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), addr, WIRE_NONE, zero, 8);
        return addr;
    }
    return ty_is_f32(elem) ? emit_const_f32(0.0f) : emit_const_f64(0);
}

static void complex_quad_copy(uint16_t dst, uint16_t src) {
    cf_ir_copy_bytes(dst, src, cf_type_size(make_type(TY_F128)), cf_ptr_size(), 65, 0, 0);
}

static int32_t complex_part_offset(CType type, bool imaginary) {
    return imaginary ? (int32_t)cf_type_size(cf_complex_element(type)) : 0;
}

static uint16_t complex_part_load(CType type, uint16_t addr, bool imaginary) {
    CType elem = cf_complex_element(type);
    int32_t off = complex_part_offset(type, imaginary);
    if (ty_is_quad(elem))
        return off ? emit_node(OP_ADD, FLAG_PURE, 0, addr, emit_const_int(off), WIRE_NONE, 0) : addr;
    return emit_node(OP_MEM_LD, FLAG_PURE | type_wire_flags(elem),
                     MEM_AUX(type_to_mem_kind(elem), 0), addr, WIRE_NONE, WIRE_NONE, off);
}

static void complex_part_store(CType type, uint16_t addr, bool imaginary, uint16_t value) {
    CType elem = cf_complex_element(type);
    int32_t off = complex_part_offset(type, imaginary);
    if (ty_is_quad(elem)) {
        uint16_t dst = off ? emit_node(OP_ADD, FLAG_PURE, 0, addr, emit_const_int(off), WIRE_NONE, 0) : addr;
        complex_quad_copy(dst, value);
        return;
    }
    emit_node(OP_MEM_ST, type_wire_flags(elem), MEM_AUX(type_to_mem_kind(elem), 0),
              addr, WIRE_NONE, value, off);
}

static uint16_t complex_make(CType type, uint16_t re, uint16_t im) {
    uint32_t off = reserve_local_storage(type, 0);
    uint16_t addr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                              WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
    complex_part_store(type, addr, false, re);
    complex_part_store(type, addr, true, im);
    return addr;
}

static uint16_t complex_coerce(uint16_t w, CType from, CType to) {
    if (cf_type_is_complex(to)) {
        CType elem = cf_complex_element(to);
        if (cf_type_is_complex(from)) {
            if (from.base == to.base) return w;
            CType felem = cf_complex_element(from);
            uint16_t re = coerce_wire(complex_part_load(from, w, false), felem, elem);
            uint16_t im = coerce_wire(complex_part_load(from, w, true), felem, elem);
            return complex_make(to, re, im);
        }
        uint16_t re = coerce_wire(w, from, elem);
        return complex_make(to, re, complex_zero(elem));
    }
    /* A complex operand converted to a real type keeps its real part. */
    CType felem = cf_complex_element(from);
    uint16_t re = complex_part_load(from, w, false);
    if (to.base == TY_BOOL && !to.ptr_depth && !to.is_array) {
        CType boolean = make_type(TY_BOOL);
        uint16_t im = complex_part_load(from, w, true);
        uint16_t rnz = coerce_wire(re, felem, boolean);
        uint16_t inz = coerce_wire(im, felem, boolean);
        return emit_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, rnz, inz, WIRE_NONE, 0);
    }
    return coerce_wire(re, felem, to);
}

static uint32_t alloc_label(void) {
    return cf_new_label((int)cur_line());
}

/* Synth-level always_inline state: while nonzero, `return` statements in
 * the inlined callee body become writes to the result flop plus a jump to
 * s_inline_end_lbl in the caller. */
static int s_inline_depth;
/* Ancestor callee ids of the active synth-inline expansions, indexed by
 * depth: expanding a callee that is already an ancestor (direct or mutual
 * recursion) can never terminate on its own, so it falls back to a call. */
static uint16_t s_inline_chain[24];
static uint32_t s_inline_end_lbl;
static void prescan_asm_memory_operands(const FuncBodyInfo *body);
static uint16_t s_inline_result_slot;
static CType s_inline_ret_type;

static void emit_label(uint32_t lbl) {
    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl);
}

/* ============================================================================
 * Flip-Flop SSA Wire Tracking (Latch & Invalidate at CFG Boundaries)
 * ============================================================================ */
/* High-water mark of slots ever allocated in this process.  Entries at
 * or above it have never been written since the one-time seed reset
 * below, so cache resets only need to cover [0, s_var_touched_max)
 * instead of all MAX_LOCALS slots (flush_and_invalidate runs at every
 * branch).  flush_dirty_flops folds the current core's num_locals in
 * on every call (branches, scope exits, function completion), so any
 * written slot is always below the mark by the next reset. */
static uint32_t s_var_touched_max;
static bool s_var_seeded;
static void var_cache_reset(void) {
    if (s_cur_core && (uint32_t)s_cur_core->num_locals > s_var_touched_max)
        s_var_touched_max = (uint32_t)s_cur_core->num_locals;
    uint32_t n = s_var_touched_max;
    if (!s_var_seeded) { n = MAX_LOCALS; s_var_seeded = true; }
    for (uint32_t i = 0; i < n; i++) {
        s_var_wire[i]  = WIRE_NONE;
        s_var_dirty[i] = 0;
    }
}

static void flush_dirty_flops(void) {
    if (s_cur_core && (uint32_t)s_cur_core->num_locals > s_var_touched_max)
        s_var_touched_max = (uint32_t)s_cur_core->num_locals;
    for (uint32_t i = 0; i < s_local_count; i++) {
        if (!s_locals[i].on_stack) {
            uint16_t slot = s_locals[i].slot;
            if (s_var_dirty[slot] && s_var_wire[slot] != WIRE_NONE) {
                uint8_t fl = s_cur_core->slots[slot].is_fp
                           ? (FLAG_FLOAT | (s_cur_core->slots[slot].is_f32 ? FLAG_F32 : 0))
                           : 0;
                emit_node(OP_FFLOP_WR, fl, 0, s_var_wire[slot], WIRE_NONE, WIRE_NONE, (int32_t)slot);
                s_var_dirty[slot] = 0;
            }
        }
    }
}

static void flush_and_invalidate_flops(void) {
    flush_dirty_flops();
    var_cache_reset();
}

/* Flush once before control can leave the block. The branch and label
 * nodes themselves never read or dirty the variable cache. */
static void emit_cond_branch(uint8_t op, uint16_t cond, uint32_t label) {
    flush_and_invalidate_flops();
    emit_node(op, 0, 0, cond, WIRE_NONE, WIRE_NONE, (int32_t)label);
}

static void emit_block_label(uint32_t label) {
    flush_and_invalidate_flops();
    emit_label(label);
}

static uint16_t read_flop(uint16_t slot) {
    if (s_var_wire[slot] != WIRE_NONE) {
        return s_var_wire[slot];
    }
    uint8_t fl = FLAG_PURE;
    if (s_cur_core->slots[slot].is_fp) {
        fl |= FLAG_FLOAT;
        if (s_cur_core->slots[slot].is_f32) fl |= FLAG_F32;
    }
    uint16_t w = emit_node(OP_FFLOP_RD, fl, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)slot);
    s_var_wire[slot] = w;
    return w;
}

static void write_flop(uint16_t slot, uint16_t wire) {
    s_var_wire[slot]  = wire;
    s_var_dirty[slot] = 1;
}

/* ============================================================================
 * Type Conversion / Coercion Helpers
 * ============================================================================ */
static uint16_t convert_quad(uint16_t wire, CType from, CType to);
static uint16_t convert_wide(uint16_t wire, CType from, CType to);
static uint16_t convert_i128(uint16_t wire, CType from, CType to);

static uint16_t coerce_wire(uint16_t w, CType from, CType to) {
    if (ty_is_128int(from) || ty_is_128int(to)) {
        if (ty_is_128int(from) && ty_is_128int(to)) return w;
        if (ty_is_128int(to)) {
            if (from.ptr_depth || from.is_array || ty_is_struct(from))
                cf_die((int)cur_line(), "conversion to __int128 from this type is not supported yet");
            if (ty_is_float(from)) return convert_i128(w, from, to);
            uint32_t off = reserve_local_storage(to, 0);
            uint16_t addr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
            uint16_t lo = coerce_wire(w, from, make_type(TY_U64));
            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), addr, WIRE_NONE, lo, 0);
            uint16_t hi = ty_is_unsigned(from)
                ? emit_const_int(0)
                : emit_node(OP_ASR_IMM, FLAG_PURE, 63, lo, WIRE_NONE, WIRE_NONE, 0);
            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), addr, WIRE_NONE, hi, 8);
            return addr;
        }
        if (ty_is_struct(to))
            cf_die((int)cur_line(), "conversion from __int128 to this type is not supported yet");
        if (ty_is_float(to)) return convert_i128(w, from, to);
        if (to.ptr_depth || to.is_array) return w;
        uint16_t lo = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_I64, 0), w, WIRE_NONE, WIRE_NONE, 0);
        return coerce_wire(lo, make_type(TY_U64), to);
    }
    if (cf_type_is_complex(from) || cf_type_is_complex(to)) return complex_coerce(w, from, to);
    if (ty_is_quad(from) || ty_is_quad(to)) return convert_quad(w, from, to);
    if (ty_is_wide_int(from) || ty_is_wide_int(to)) return convert_wide(w, from, to);
    if (ty_is_struct(from) || ty_is_struct(to)) {
        if (!ty_is_struct(from) || !ty_is_struct(to) || from.base != to.base)
            cf_die((int)cur_line(), "incompatible struct/union conversion");
        return w;
    }
    if (from.ptr_depth > 0 || from.is_array) {
        if (to.ptr_depth > 0 || to.is_array) return w;
        if (to.base == TY_BOOL) {
            uint16_t z = emit_const_int(0);
            return emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, w, z, WIRE_NONE, 0);
        }
        if (ty_is_float(to))
            cf_die((int)cur_line(), "cannot convert pointer to floating-point type");
        from = word_int_type(true);
    }
    if (to.ptr_depth > 0 || to.is_array) {
        if (ty_is_float(from))
            cf_die((int)cur_line(), "cannot convert floating-point type to pointer");
        return w;
    }

    bool f_flt = ty_is_float(from);
    bool t_flt = ty_is_float(to);

    if (f_flt && t_flt) {
        if (from.base == TY_F32 && to.base == TY_F64) {
            return emit_node(OP_F32_TO_F64, FLAG_PURE | FLAG_FLOAT, 0, w, WIRE_NONE, WIRE_NONE, 0);
        }
        if (from.base == TY_F64 && to.base == TY_F32) {
            return emit_node(OP_F64_TO_F32, FLAG_PURE | FLAG_FLOAT | FLAG_F32, 0, w, WIRE_NONE, WIRE_NONE, 0);
        }
        return w;
    }
    if (!f_flt && t_flt) {
        uint8_t op = ty_is_unsigned(from) ? OP_UTOF : OP_ITOF;
        return emit_node(op, FLAG_PURE | type_wire_flags(to), 0, w, WIRE_NONE, WIRE_NONE, 0);
    }
    if (f_flt && !t_flt) {
        if (to.base == TY_BOOL) {
            uint16_t z = ty_is_f32(from) ? emit_const_f32(0.0f) : emit_const_f64(0);
            return emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL | (ty_is_f32(from) ? FLAG_F32 : 0),
                             CC_NE, w, z, WIRE_NONE, 0);
        }
        uint8_t op = ty_is_unsigned(to) ? OP_FTOU : OP_FTOI;
        uint16_t iw = emit_node(op, FLAG_PURE | (ty_is_f32(from) ? FLAG_F32 : 0), 0, w, WIRE_NONE, WIRE_NONE, 0);
        if (to.base == TY_I8)  return emit_node(OP_SXTB, FLAG_PURE, 0, iw, WIRE_NONE, WIRE_NONE, 0);
        if (to.base == TY_U8)  return emit_node(OP_UXTB, FLAG_PURE | FLAG_NONNEG, 0, iw, WIRE_NONE, WIRE_NONE, 0);
        if (to.base == TY_I16) return emit_node(OP_SXTH, FLAG_PURE, 0, iw, WIRE_NONE, WIRE_NONE, 0);
        if (to.base == TY_U16) return emit_node(OP_UXTH, FLAG_PURE | FLAG_NONNEG, 0, iw, WIRE_NONE, WIRE_NONE, 0);
        if (to.base == TY_I32) return emit_node(OP_SXTW, FLAG_PURE, 0, iw, WIRE_NONE, WIRE_NONE, 0);
        if (to.base == TY_U32) return emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, iw, WIRE_NONE, WIRE_NONE, 0);
        return iw;
    }

    /* Int -> Int conversions */
    if (from.base == to.base) return w;
    if (to.base == TY_BOOL) {
        uint16_t z = emit_const_int(0);
        return emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, w, z, WIRE_NONE, 0);
    }
    switch (to.base) {
    case TY_I8:  return emit_node(OP_SXTB, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
    case TY_U8:  return emit_node(OP_UXTB, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
    case TY_I16: return emit_node(OP_SXTH, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
    case TY_U16: return emit_node(OP_UXTH, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
    case TY_I32: return emit_node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
    case TY_U32: return emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
    case TY_I64:
    case TY_U64:
        /* Ensure 32-bit unsigned promoted properly if coming from narrow/signed */
        if (from.base == TY_U32) return emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        if (from.base == TY_I32) return emit_node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
        if (from.base == TY_U16) return emit_node(OP_UXTH, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        if (from.base == TY_I16) return emit_node(OP_SXTH, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
        if (from.base == TY_U8)  return emit_node(OP_UXTB, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        if (from.base == TY_I8)  return emit_node(OP_SXTB, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
        return w;
    default:
        return w;
    }
}

/* --- Runtime signed-overflow checks (--overflow-checks) -------------------
 * Emits `if (overflowed) trap;` right after an arithmetic result.  a/b are the
 * operands already coerced to ct and w is the raw 64-bit result of nop.
 * Only signed 32/64-bit arithmetic is checked: unsigned wraps by definition,
 * narrower types are promoted to int first, and pointers are not arithmetic
 * values.  The trap is OP_BREAKPOINT (int3/brk/ebreak/unreachable), the same
 * op the checked frontend uses, so it needs no runtime and works bare-metal.
 * On hosted targets the trap first writes a diagnostic to fd 2, so a failed
 * run says which function and line overflowed instead of dying silently.
 * Embedded images trap bare, importing nothing and writing nothing: they run
 * inside processes that are not theirs.
 */
#ifndef CF_EMBED
static int overflow_write_extern(void) {
    /* write(2) is POSIX; Windows' UCRT spells it _write. */
    CfStr name = (g_cf.target_os == CF_OS_WINDOWS) ? CF_STR_LIT("_write") : CF_STR_LIT("write");
    int id = cf_synth_find_symbol(SYM_EXTERN, name);
    if (id >= 0) return id;
    if (g_cf.extern_count >= MAX_EXTERNS) cf_die(0, "too many externs for overflow checks");
    id = (int)g_cf.extern_count++;
    ExternFn *fn = &g_cf.externs[id];
    memset(fn, 0, sizeof(*fn));
    sym_index_add(SYM_EXTERN, id, cf_str_terminate(fn->name, name));
    fn->ret_type   = make_type(TY_I64);            /* ssize_t */
    fn->num_params = 3;
    fn->param_offset = cf_reserve_param_types(3);
    CType *params = g_cf.param_types + fn->param_offset;
    params[0] = make_type(TY_I32);                 /* int fd */
    params[1] = cf_ptr_to(make_type(TY_VOID));     /* const void *buf */
    params[2] = make_type(TY_I64);                 /* size_t count */
    return id;
}
#endif

static void emit_trap(const char *what) {
#ifdef CF_EMBED
    (void)what;
#else
    if (g_cf.target_arch != ARCH_WASM && !(g_cf.cli_flags & (CLI_BARE_METAL | CLI_VERILOG))) {
        char msg[160];
        int n = snprintf(msg, sizeof msg,
                         "cfabric: %s in %s at line %u\n",
                         what, s_cur_core->name, (unsigned)cur_line());
        if (n > 0 && (size_t)n < sizeof msg) {
            uint32_t off = cf_store_literal(msg, (size_t)n);
            int eid = overflow_write_extern();
            uint16_t fd  = emit_const_int(2);
            uint16_t buf = emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
            uint16_t len = emit_const_int(n);
            uint16_t args[3] = { fd, buf, len };
            for (uint8_t i = 0; i < 3; i++) {
                uint16_t an = emit_node(OP_ARG, 0, i, args[i], WIRE_NONE, WIRE_NONE, 0);
                g_cf.nodes[an].next = UINT16_MAX;
            }
            emit_node(OP_EXTERN_CALL, 0, 3, WIRE_NONE, WIRE_NONE, WIRE_NONE, eid);
        }
    }
#endif
    emit_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
}

/* Branch over a trap when ovf is zero.  The condition is consumed here, so the
 * caller may keep using values defined before the split after the join label. */
static void emit_trap_guard(uint16_t ovf, const char *what) {
    uint32_t lbl_ok = alloc_label();
    emit_cond_branch(OP_BRZ, ovf, lbl_ok);
    emit_trap(what);
    emit_label(lbl_ok);
}

static unsigned integer_width(CType type) {
    if (ty_is_128int(type)) return 128;
    if (type.ptr_depth || type.is_array || type.base < TY_BOOL || type.base > TY_U64) return 0;
    return type.base == TY_BOOL ? 1 : cf_type_size(type) * 8;
}

static int64_t signed_maximum(unsigned width) {
    if (width >= 64) return INT64_MAX;
    return INT64_MAX >> (64 - width);
}

static void check_signed_range(uint16_t value, unsigned width, bool unsigned_source) {
    int64_t max = signed_maximum(width);
    uint16_t bad = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, unsigned_source ? CC_HI : CC_GT,
                             value, emit_const_int(max), WIRE_NONE, 0);
    if (!unsigned_source) {
        uint16_t low = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                                 value, emit_const_int(-max - 1), WIRE_NONE, 0);
        bad = emit_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, bad, low, WIRE_NONE, 0);
    }
    emit_trap_guard(bad, "integer conversion out of range");
}

/* A source conversion checks the value. Internal wire coercions also
 * normalize low bits after loads and must remain usable for that purpose. */
static uint16_t convert_value(uint16_t value, CType from, CType to) {
    if (s_check_overflow) {
        unsigned source = integer_width(from), dest = integer_width(to);
        bool unsigned_source = ty_is_unsigned(from);
        if (source && dest > 1 && !ty_is_unsigned(to) &&
            (source > dest || (source == dest && unsigned_source))) {
            uint16_t full = coerce_wire(value, from, make_type(unsigned_source ? TY_U64 : TY_I64));
            check_signed_range(full, dest, unsigned_source);
        }
    }
    return coerce_wire(value, from, to);
}

static void emit_overflow_check(uint8_t nop, uint16_t a, uint16_t b, uint16_t w, CType ct) {
    if (!s_check_overflow) return;
    if (ct.ptr_depth > 0 || ct.is_array || ty_is_float(ct) || ty_is_unsigned(ct)) return;
    if (ct.base != TY_I32 && ct.base != TY_I64) return;
    if (nop != OP_ADD && nop != OP_SUB && nop != OP_MUL && nop != OP_NEG) return;

    uint16_t ovf;
    if (ct.base == TY_I32) {
        /* Both operands are sign-extended int32 values, so the 64-bit result
         * is exact; it overflows iff it does not fit back into int32. */
        uint16_t r32 = emit_node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
        ovf = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, r32, w, WIRE_NONE, 0);
    } else if (nop == OP_NEG) { /* INT64_MIN is the only value without a positive twin. */
        uint16_t minv = emit_const_int((int64_t)((uint64_t)1 << 63));
        ovf = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, a, minv, WIRE_NONE, 0);
    } else {
        ovf = cf_ir_i64_overflow(nop, a, b, w);
    }
    emit_trap_guard(ovf, "signed integer overflow");
}

/* INT_MIN / -1 (and INT_MIN % -1) is the one signed division overflow.  It has
 * to be checked BEFORE the division: x86-64 `idiv` raises SIGFPE on it. */
static void emit_div_overflow_check(uint16_t a, uint16_t b, CType ct) {
    if (!s_check_overflow) return;
    if (ct.ptr_depth > 0 || ct.is_array || ty_is_float(ct) || ty_is_unsigned(ct)) return;
    if (ct.base != TY_I32 && ct.base != TY_I64) return;

    int64_t minimum = ct.base == TY_I32 ? INT32_MIN : INT64_MIN;
    emit_trap_guard(cf_ir_div_overflow(a, b, minimum), "signed integer overflow");
}

/* Division or remainder by zero is undefined for both signedness classes, and
 * ARM64's sdiv/udiv silently return 0 instead of faulting like x86-64. */
static void emit_div_zero_check(uint16_t b) {
    if (!s_check_overflow) return;
    uint16_t is_zero = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, b,
                                 emit_const_int(0), WIRE_NONE, 0);
    emit_trap_guard(is_zero, "division by zero");
}

/* Shifting by a negative count or by the operand width (or more) is undefined.
 * A single unsigned compare catches both: a negative count is a huge unsigned
 * value.  The width follows the promoted left operand, not the value. */
static unsigned shift_width(CType type) {
    return type.base == TY_I32 || type.base == TY_U32 ? 32 : 64;
}

static void emit_shift_check(uint16_t lhs, uint16_t count, CType ct, bool left) {
    if (!s_check_overflow) return;
    if (ct.ptr_depth > 0 || ct.is_array || ty_is_float(ct)) return;
    unsigned width = shift_width(ct);
    uint16_t bad = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, count, emit_const_int(width), WIRE_NONE, 0);
    emit_trap_guard(bad, "shift count out of range");
    if (left && !ty_is_unsigned(ct)) {
        uint16_t limit = emit_node(OP_LSR, FLAG_PURE, 0, emit_const_int(signed_maximum(width)),
                                   count, WIRE_NONE, 0);
        /* The unsigned comparison also rejects a negative left operand. */
        bad = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HI, lhs, limit, WIRE_NONE, 0);
        emit_trap_guard(bad, "signed left shift out of range");
    }
}

static CType usual_arith_type(CType a, CType b) {
    if (ty_is_quad(a) || ty_is_quad(b)) return make_type(TY_F128);
    if (a.unsupported_long_double || b.unsupported_long_double) return long_double_type();
    if (a.base == TY_F64 || b.base == TY_F64) return make_type(TY_F64);
    if (a.base == TY_F32 || b.base == TY_F32) return make_type(TY_F32);
    if (cf_target_int16()) {
        /* Integer promotion first: char, bool and signed short promote to
         * 16-bit int; unsigned short (and unsigned int) stays unsigned.
         * Then long (32-bit) wins over int; unsigned wins within a rank. */
        bool is_long = a.base == TY_I32 || a.base == TY_U32 ||
                       b.base == TY_I32 || b.base == TY_U32;
        bool is_uns = a.base == TY_U32 || b.base == TY_U32 ||
                      a.base == TY_U16 || b.base == TY_U16;
        if (is_long) return make_type(is_uns ? TY_U32 : TY_I32);
        return make_type(is_uns ? TY_U16 : TY_I16);
    }
    if (a.base == TY_U64 || b.base == TY_U64) return make_type(TY_U64);
    if (a.base == TY_I64 || b.base == TY_I64) return make_type(TY_I64);
    if (a.base == TY_U32 || b.base == TY_U32) return make_type(TY_U32);
    return make_type(TY_I32);
}

/* ============================================================================
 * Constant Expression Parser (Array Sizes, Enum Values, Case Labels, Globals)
 * ============================================================================ */

static uint32_t parse_sizeof(void);
static int binop_prec(uint16_t kind);
static bool ptrauth_enabled(void);
static uint64_t ptrauth_string_discriminator(uint32_t line);

static long double token_float_value(const Token *token) {
    if (token->len == TOKEN_FLOAT128) {
        return cf_unpack_extended(g_cf.str_pool + token->val);
    }
    double value;
    memcpy(&value, &token->val, sizeof(value));
    return value;
}

static uint32_t parse_subobject_offset(CType *type, bool first_member) {
    uint64_t offset = 0;
    for (;;) {
        if (first_member || peek_kind() == TOK_DOT) {
            if (!first_member) cf_token_pos++;
            if (!ty_is_struct(*type) || !type_record(*type)->defined)
                cf_die((int)cur_line(), "member designator requires a complete struct or union");
            if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected member name");
            RecordMember member = require_field(type_record(*type), tok_name(cur_tok()));
            cf_token_pos++;
            if (member.field->bit_size) cf_die((int)cur_line(), "bit-field has no addressable offset");
            offset += member.offset;
            *type = member.field->type;
            first_member = false;
        } else if (peek_kind() == TOK_LBRACK) {
            if (!type->is_array || type->ptr_to_arr)
                cf_die((int)cur_line(), "constant subscript requires an array object");
            cf_token_pos++;
            int64_t index = cf_parse_const_expr();
            expect_tok(TOK_RBRACK, "']' after constant subscript");
            if (index < 0 || index > UINT32_MAX) cf_die((int)cur_line(), "constant subscript out of range");
            *type = cf_deref_type(*type);
            offset += (uint64_t)index * cf_type_size(*type);
        } else {
            return (uint32_t)offset;
        }
        if (offset > UINT32_MAX) cf_die((int)cur_line(), "subobject offset out of range");
    }
}

static uint32_t parse_offsetof_args(void) {
    CType type = cf_parse_type_name();
    expect_tok(TOK_COMMA, "',' before offsetof member designator");
    uint32_t offset = parse_subobject_offset(&type, true);
    expect_tok(TOK_RPAREN, "')' after offsetof");
    return offset;
}

static uint32_t parse_alignof(void) {
    /* __alignof__ takes a type name or an unevaluated expression
     * (__alignof__(ai->groups[0].cpu_map[0])); cf_synth_typeof_operand
     * already disambiguates the two exactly like typeof. */
    cf_token_pos++;   /* past alignof keyword, at '(' */
    return cf_required_alignment(cf_synth_typeof_operand());
}

typedef struct {
    uint64_t bits;
    CType type;
    long double fp;      /* the value, when `type` is floating point */
    long double fp_im;   /* imaginary part when `is_complex` */
    bool is_complex;     /* the value is a _Complex constant */
} ConstInt;

static CType int_literal_type(const Token *t) {
    bool u = (t->len & 1) != 0;
    bool l = (t->len & 2) != 0;
    bool ll = (t->len & 8) != 0;   /* long long suffix (64-bit on ILP32/ILP16) */
    if (cf_target_int16()) {
        /* 16-bit int, 32-bit long.  Hex/octal/binary literals may take the
         * unsigned type at each rank (C99 6.4.4.1). */
        bool nondec = (t->len & 4) != 0;
        uint64_t v = (uint64_t)t->val;
        if (ll) return make_type(u ? TY_U64 : (v <= INT64_MAX ? TY_I64 : TY_U64));
        if (l) {
            if (u || nondec) return make_type(v <= UINT32_MAX ? (u || v > INT32_MAX ? TY_U32 : TY_I32)
                                                              : TY_U64);
            if (v <= INT32_MAX) return make_type(TY_I32);
            return make_type(TY_I64);
        }
        if (!u && !nondec) {
            if (v <= INT16_MAX) return make_type(TY_I16);
            if (v <= INT32_MAX) return make_type(TY_I32);
            return make_type(TY_I64);
        }
        if (!u && v <= INT16_MAX) return make_type(TY_I16);
        if (v <= UINT16_MAX) return make_type(TY_U16);
        if (v <= INT32_MAX) return make_type(TY_I32);
        if (v <= UINT32_MAX) return make_type(TY_U32);
        return make_type(u ? TY_U64 : TY_I64);
    }
    bool nondec = (t->len & 4) != 0;
    uint64_t v = (uint64_t)t->val;
    if (cf_target_ilp32()) {
        /* ILP32: int and long are 32 bits, long long is 64 bits.  L/UL
         * literals stay 32-bit unless the value needs long long; LL/ULL are
         * always 64-bit. */
        if (ll) return make_type(u ? TY_U64 : (v <= INT64_MAX ? TY_I64 : TY_U64));
        if (u) return make_type(v <= UINT32_MAX ? TY_U32 : TY_U64);
        if (l) {
            if (v <= INT32_MAX) return make_type(TY_I32);
            if (nondec && v <= UINT32_MAX) return make_type(TY_U32);
            return make_type(v <= INT64_MAX ? TY_I64 : TY_U64);
        }
        if (!nondec) {
            if (v <= INT32_MAX) return make_type(TY_I32);
            return make_type(v <= INT64_MAX ? TY_I64 : TY_U64);
        }
        if (v <= INT32_MAX) return make_type(TY_I32);
        if (v <= UINT32_MAX) return make_type(TY_U32);
        if (v <= INT64_MAX) return make_type(TY_I64);
        return make_type(TY_U64);
    }
    if (u && (l || ll)) return make_type(TY_U64);
    if (u) return make_type(v <= UINT32_MAX ? TY_U32 : TY_U64);
    if (l || ll) {
        if (!nondec || v <= INT64_MAX) return make_type(TY_I64);
        return make_type(TY_U64);
    }
    if (!nondec) {
        if (v <= INT32_MAX) return make_type(TY_I32);
        return make_type(v <= INT64_MAX ? TY_I64 : TY_U64);
    }
    /* Octal, hexadecimal and binary constants may take an unsigned type at
     * each rank (C99 6.4.4.1). */
    if (v <= INT32_MAX) return make_type(TY_I32);
    if (v <= UINT32_MAX) return make_type(TY_U32);
    if (v <= INT64_MAX) return make_type(TY_I64);
    return make_type(TY_U64);
}

static ConstInt int_constant(uint64_t bits, CType type) {
    if (!ty_is_ptr_or_arr(type)) {
        switch (type.base) {
        case TY_BOOL: bits = bits != 0; break;
        case TY_I8:   bits = (int8_t)bits; break;
        case TY_U8:   bits = (uint8_t)bits; break;
        case TY_I16:  bits = (int16_t)bits; break;
        case TY_U16:  bits = (uint16_t)bits; break;
        case TY_I32:  bits = (int32_t)bits; break;
        case TY_U32:  bits = (uint32_t)bits; break;
        default: break;
        }
    }
    return (ConstInt){.bits = bits, .type = type};
}

static ConstInt parse_const_cond(bool evaluate);
static ConstInt parse_const_prec(int min_prec, bool evaluate);

static void check_const_signed_range(ConstInt value, unsigned width, int line) {
    int64_t max = signed_maximum(width);
    bool outside = ty_is_unsigned(value.type) ? value.bits > (uint64_t)max :
                   (int64_t)value.bits < -max - 1 || (int64_t)value.bits > max;
    if (outside) cf_die(line, "integer conversion out of range");
}

static uint64_t convert_const_int(ConstInt value, CType to, bool evaluate, int line) {
    if (evaluate && s_check_overflow) {
        unsigned dest = integer_width(to);
        if (dest > 1 && !ty_is_unsigned(to) && integer_width(value.type))
            check_const_signed_range(value, dest, line);
    }
    return value.bits;
}

static bool const_is_fp(CType type) {
    return ty_is_float(type) || ty_is_quad(type);
}

/* Rounds to the precision of a real `type`, from a value that is either exact
 * or already of that precision. */
static long double round_fp(long double value, CType type) {
    if (ty_is_f32(type)) return (float)value;
    if (ty_is_quad(type)) return value;
    return (double)value;
}

static ConstInt fp_constant(long double value, CType type) {
    if (cf_type_is_complex(type))
        return (ConstInt){.type = type, .fp = round_fp(value, cf_complex_element(type)),
                          .is_complex = true};
    return (ConstInt){.type = type, .fp = round_fp(value, type)};
}

static ConstInt complex_constant(long double re, long double im, CType type) {
    CType elem = cf_complex_element(type);
    return (ConstInt){.type = type, .fp = round_fp(re, elem),
                      .fp_im = round_fp(im, elem), .is_complex = true};
}

static bool const_truth(ConstInt value) {
    if (value.is_complex) return value.fp != 0 || value.fp_im != 0;
    return const_is_fp(value.type) ? value.fp != 0 : value.bits != 0;
}

/* Converts straight to the destination's precision: through a wider type,
 * an integer would be rounded twice. */
static long double int_to_fp(ConstInt value, CType to) {
    bool u = ty_is_unsigned(value.type);
    int64_t s = (int64_t)value.bits;
    if (ty_is_f32(to)) return u ? (float)value.bits : (float)s;
    if (!ty_is_quad(to)) return u ? (double)value.bits : (double)s;
    return u ? (long double)value.bits : (long double)s;
}

static uint64_t fp_to_int(long double value, CType to, bool evaluate, int line) {
    if (to.base == TY_BOOL) return value != 0;
    unsigned width = integer_width(to);
    if (!width) cf_die(line, "invalid floating-point conversion in constant expression");
    bool u = ty_is_unsigned(to);
    long double limit = (long double)(UINT64_C(1) << (width - 1)) * (u ? 2 : 1);
    /* -limit - 1 rounds to -limit where long double is double. */
    bool above = u ? value > -1 : value >= -limit || value > -limit - 1;
    if (!(above && value < limit)) {
        if (evaluate) cf_die(line, "floating-point conversion out of range");
        return 0;
    }
    if (u && value >= 0x1p63L) return (uint64_t)value;
    return (uint64_t)(int64_t)value;
}

static ConstInt convert_const(ConstInt value, CType to, bool evaluate, int line) {
    if (cf_type_is_complex(to)) {
        if (value.is_complex) return complex_constant(value.fp, value.fp_im, to);
        CType elem = cf_complex_element(to);
        if (const_is_fp(value.type)) return complex_constant(value.fp, 0, to);
        return complex_constant((long double)int_to_fp(value, elem), 0, to);
    }
    if (value.is_complex) {
        /* Conversion to a real type keeps the real part (C99 6.3.1.7). */
        if (to.base == TY_BOOL && !to.ptr_depth) return int_constant(const_truth(value), to);
        if (const_is_fp(to)) return fp_constant(value.fp, to);
        return int_constant(fp_to_int(value.fp, to, evaluate, line), to);
    }
    if (const_is_fp(to)) {
        if (const_is_fp(value.type)) return fp_constant(value.fp, to);
        return fp_constant(int_to_fp(value, to), to);
    }
    if (const_is_fp(value.type)) return int_constant(fp_to_int(value.fp, to, evaluate, line), to);
    return int_constant(convert_const_int(value, to, evaluate, line), to);
}

/* In the precision of `type`, which both operands already have. */
static long double fp_arithmetic(uint16_t op, long double l, long double r, CType type) {
    if (ty_is_f32(type)) {
        float a = (float)l, b = (float)r;
        return op == TOK_PLUS ? a + b : op == TOK_MINUS ? a - b : op == TOK_STAR ? a * b : a / b;
    }
    if (!ty_is_quad(type)) {
        double a = (double)l, b = (double)r;
        return op == TOK_PLUS ? a + b : op == TOK_MINUS ? a - b : op == TOK_STAR ? a * b : a / b;
    }
    return op == TOK_PLUS ? l + r : op == TOK_MINUS ? l - r : op == TOK_STAR ? l * r : l / r;
}

static CType const_complex_arith_type(CType a, CType b) {
    CType ea = cf_type_is_complex(a) ? cf_complex_element(a) : a;
    CType eb = cf_type_is_complex(b) ? cf_complex_element(b) : b;
    return cf_complex_type(usual_arith_type(ea, eb));
}

static long double const_fabs(long double x) { return x < 0 ? -x : x; }

static ConstInt const_complex_binary(uint16_t op, ConstInt lhs, ConstInt rhs, int line) {
    CType ct = const_complex_arith_type(lhs.type, rhs.type);
    CType elem = cf_complex_element(ct);
    CType int_type = cf_int_type(false);
    ConstInt l = convert_const(lhs, ct, false, line);
    ConstInt r = convert_const(rhs, ct, false, line);
    switch (op) {
    case TOK_PLUS:  return complex_constant(l.fp + r.fp, l.fp_im + r.fp_im, ct);
    case TOK_MINUS: return complex_constant(l.fp - r.fp, l.fp_im - r.fp_im, ct);
    case TOK_STAR: {
        long double re = fp_arithmetic(TOK_MINUS,
            fp_arithmetic(TOK_STAR, l.fp, r.fp, elem),
            fp_arithmetic(TOK_STAR, l.fp_im, r.fp_im, elem), elem);
        long double im = fp_arithmetic(TOK_PLUS,
            fp_arithmetic(TOK_STAR, l.fp, r.fp_im, elem),
            fp_arithmetic(TOK_STAR, l.fp_im, r.fp, elem), elem);
        return complex_constant(re, im, ct);
    }
    case TOK_SLASH: {
        long double ratio, den, re, im;
        if (const_fabs(r.fp) < const_fabs(r.fp_im)) {
            ratio = r.fp / r.fp_im;
            den = r.fp * ratio + r.fp_im;
            re = (l.fp * ratio + l.fp_im) / den;
            im = (l.fp_im * ratio - l.fp) / den;
        } else {
            ratio = r.fp_im / r.fp;
            den = r.fp_im * ratio + r.fp;
            re = (l.fp_im * ratio + l.fp) / den;
            im = (l.fp_im - l.fp * ratio) / den;
        }
        return complex_constant(re, im, ct);
    }
    case TOK_EQ: return int_constant(l.fp == r.fp && l.fp_im == r.fp_im, int_type);
    case TOK_NE: return int_constant(l.fp != r.fp || l.fp_im != r.fp_im, int_type);
    default:
        cf_die(line, "invalid complex operand in constant expression");
        return int_constant(0, int_type);
    }
}

static ConstInt const_fp_binary(uint16_t op, ConstInt lhs, ConstInt rhs, int line) {
    CType int_type = cf_int_type(false);
    if (op == TOK_LAND) return int_constant(const_truth(lhs) && const_truth(rhs), int_type);
    if (op == TOK_LOR) return int_constant(const_truth(lhs) || const_truth(rhs), int_type);
    if (lhs.is_complex || rhs.is_complex || cf_type_is_complex(lhs.type) || cf_type_is_complex(rhs.type))
        return const_complex_binary(op, lhs, rhs, line);
    CType type = usual_arith_type(lhs.type, rhs.type);
    long double l = convert_const(lhs, type, false, line).fp;
    long double r = convert_const(rhs, type, false, line).fp;
    switch (op) {
    case TOK_PLUS: case TOK_MINUS: case TOK_STAR: case TOK_SLASH:
        return fp_constant(fp_arithmetic(op, l, r, type), type);
    case TOK_LT: return int_constant(l < r, int_type);
    case TOK_LE: return int_constant(l <= r, int_type);
    case TOK_GT: return int_constant(l > r, int_type);
    case TOK_GE: return int_constant(l >= r, int_type);
    case TOK_EQ: return int_constant(l == r, int_type);
    case TOK_NE: return int_constant(l != r, int_type);
    default:
        cf_die(line, "invalid floating-point operand in constant expression");
        return int_constant(0, int_type);
    }
}

static bool s_const_expr_in_array_bound;

/* Probing state for a block-scope array bound that may be a run-time value.
 * Nothing is emitted by the constant-expression parser, so the declaration
 * path can rewind to the first token and synthesize it as an expression. */
static bool s_array_bound_probe;
static bool s_array_bound_vla;

void cf_array_bound_probe_begin(void) {
    s_array_bound_probe = true;
    s_array_bound_vla = false;
}

bool cf_array_bound_probe_end(void) {
    bool vla = s_array_bound_vla;
    s_array_bound_probe = false;
    s_array_bound_vla = false;
    return vla;
}

bool cf_const_expr_in_array_bound(bool enable) {
    bool previous = s_const_expr_in_array_bound;
    s_const_expr_in_array_bound = enable;
    return previous;
}

/* int, or the type of an L'', u'' or U'' literal. */
static CType char_literal_type(const Token *t) {
    return make_type(t->len > 1 ? (uint16_t)(t->len - 1) : (cf_target_int16() ? TY_I16 : TY_I32));
}

static void skip_const_generic_assoc(void) {
    int depth = 0;
    while (peek_kind() != TOK_EOF) {
        uint16_t tk = peek_kind();
        if (depth == 0 && (tk == TOK_COMMA || tk == TOK_RPAREN)) break;
        if (tk == TOK_LPAREN || tk == TOK_LBRACK || tk == TOK_LBRACE) depth++;
        else if (tk == TOK_RPAREN || tk == TOK_RBRACK || tk == TOK_RBRACE) {
            if (depth > 0) depth--;
        }
        cf_token_pos++;
    }
}

/* _Generic in a constant expression: pick the association by the controlling
 * expression's type, then evaluate only that one. */
static ConstInt parse_const_generic(bool evaluate) {
    uint32_t line = cur_line();
    cf_token_pos++; /* _Generic */
    expect_tok(TOK_LPAREN, "'(' after _Generic");
    ConstInt ctrl = parse_const_cond(evaluate);
    CType ctype = ctrl.type;
    if (ctype.is_array) {
        ctype.is_array = 0;
        ctype = cf_ptr_to(ctype);
    }
    expect_tok(TOK_COMMA, "',' after _Generic controlling expression");
    int32_t match_pos = -1, default_pos = -1;
    while (peek_kind() != TOK_RPAREN && peek_kind() != TOK_EOF) {
        if (peek_kind() == TOK_KW_DEFAULT) {
            cf_token_pos++;
            expect_tok(TOK_COLON, "':' after default in _Generic");
            if (default_pos < 0) default_pos = (int32_t)cf_token_pos;
        } else {
            CType assoc = cf_parse_type_name();
            expect_tok(TOK_COLON, "':' after type in _Generic");
            if (match_pos < 0 && assoc.base == ctype.base && assoc.ptr_depth == ctype.ptr_depth &&
                assoc.fn_sig == ctype.fn_sig)
                match_pos = (int32_t)cf_token_pos;
        }
        skip_const_generic_assoc();
        if (peek_kind() == TOK_COMMA) cf_token_pos++;
        else break;
    }
    expect_tok(TOK_RPAREN, "')' after _Generic");
    int32_t chosen = match_pos >= 0 ? match_pos : default_pos;
    if (chosen < 0) cf_die((int)line, "_Generic: no matching type and no default");
    uint32_t end_pos = cf_token_pos;
    cf_token_pos = (uint32_t)chosen;
    ConstInt result = parse_const_cond(evaluate);
    cf_token_pos = end_pos;
    return result;
}

/* __builtin_constant_p argument probe. cf_token_pos is just past the '(';
 * consumes through the matching ')' without evaluating anything. The
 * argument is a compile-time constant when it mentions no object, calls
 * no function and reads/writes no memory (sizeof operands are constant by
 * definition). Conservative: a non-constant verdict is always safe. */
static bool token_range_is_const(uint32_t start, uint32_t close) {
    bool is_const = true;
    for (uint32_t i = start; i < close && is_const; i++) {
        const Token *t = &g_cf.tokens[i];
        if (t->kind == TOK_KW_SIZEOF || t->kind == TOK_KW_ALIGNOF) {
            /* sizeof(type-or-expr) is always a constant: skip its operand. */
            if (i + 1 < close && g_cf.tokens[i + 1].kind == TOK_LPAREN) {
                uint32_t d = 1;
                i += 2;
                while (i < close && d) {
                    if (g_cf.tokens[i].kind == TOK_LPAREN) d++;
                    else if (g_cf.tokens[i].kind == TOK_RPAREN) d--;
                    i++;
                }
                i--;   /* the loop's i++ moves past the ')' */
            } else if (i + 1 < close) {
                i++;   /* skip the single-token operand */
            }
            continue;
        }
        switch (t->kind) {
        case TOK_IDENT: {
            CfStr name = tok_name(t);
            if (cf_str_eq(name, CF_STR_LIT("__builtin_constant_p")) ||
                cf_str_eq(name, CF_STR_LIT("__builtin_choose_expr"))) continue;
            if (cf_synth_find_symbol(SYM_ENUM, name) >= 0) continue;
            if (cf_synth_find_symbol(SYM_TYPEDEF, name) >= 0) continue;
            is_const = false;
            break;
        }
        case TOK_DOT: case TOK_ARROW: case TOK_INC: case TOK_DEC:
        case TOK_ASSIGN: case TOK_PLUSEQ: case TOK_MINUSEQ: case TOK_STAREQ:
        case TOK_SLASHEQ: case TOK_PERCENTEQ: case TOK_AMPEQ: case TOK_PIPEEQ:
        case TOK_CARETEQ: case TOK_LSHIFTEQ: case TOK_RSHIFTEQ:
            is_const = false;
            break;
        default:
            break;
        }
    }
    return is_const;
}

/* Token range folds to a compile-time constant: either it is tokenwise
 * constant, or it is a ternary whose condition folds and whose selected
 * arm folds (kernel cpu_has: `__builtin_constant_p(bit) &&
 * REQUIRED_MASK_BIT_SET(bit) ? 1 : test_cpu_cap(c, bit)` must fold to 1
 * for FPU so static_cpu_has selects the constant arm and dead
 * math-emulation arms disappear, as with GCC). */
static bool token_range_folds_const(uint32_t start, uint32_t close) {
    if (start >= close) return true;
    if (token_range_is_const(start, close)) return true;
    /* Strip parentheses wrapping the whole range. */
    if (g_cf.tokens[start].kind == TOK_LPAREN) {
        uint32_t depth = 0;
        for (uint32_t i = start; i < close; i++) {
            uint16_t k = g_cf.tokens[i].kind;
            if (k == TOK_LPAREN) depth++;
            else if (k == TOK_RPAREN && --depth == 0)
                return i == close - 1 && token_range_folds_const(start + 1, close - 1);
        }
        return false;
    }
    /* Find a top-level ternary. */
    uint32_t quest = UINT32_MAX, colon = UINT32_MAX;
    int depth = 0;
    unsigned nest = 0;
    for (uint32_t i = start; i < close; i++) {
        uint16_t k = g_cf.tokens[i].kind;
        if (k == TOK_LPAREN || k == TOK_LBRACK || k == TOK_LBRACE) depth++;
        else if (k == TOK_RPAREN || k == TOK_RBRACK || k == TOK_RBRACE) depth--;
        else if (depth == 0 && k == TOK_QUEST) {
            if (quest == UINT32_MAX) quest = i;
            else nest++;
        } else if (depth == 0 && k == TOK_COLON && quest != UINT32_MAX) {
            if (nest == 0) { colon = i; break; }
            nest--;
        }
    }
    if (quest == UINT32_MAX || colon == UINT32_MAX) return false;
    if (!token_range_folds_const(start, quest)) return false;
    /* Evaluate the (foldable) condition with the constant parser.  Its
     * token range is token-const or folds, so it cannot die on a
     * non-constant identifier in the taken path. */
    uint32_t saved = cf_token_pos;
    cf_token_pos = start;
    ConstInt cond = parse_const_prec(1, true);
    cf_token_pos = saved;
    bool take = const_truth(cond);
    if (colon == quest + 1)   /* GNU omitted middle operand */
        return take ? token_range_folds_const(start, quest)
                    : token_range_folds_const(colon + 1, close);
    return take ? token_range_folds_const(quest + 1, colon)
                : token_range_folds_const(colon + 1, close);
}

static int builtin_constant_p_arg(void) {
    uint32_t start = cf_token_pos;
    uint32_t depth = 1, close = start;
    for (;;) {
        uint16_t k = g_cf.tokens[close].kind;
        if (k == TOK_EOF) cf_die((int)cur_line(), "unterminated __builtin_constant_p argument");
        if (k == TOK_LPAREN) depth++;
        else if (k == TOK_RPAREN && --depth == 0) break;
        close++;
    }
    bool is_const = token_range_folds_const(start, close);
    cf_token_pos = close + 1;
    return is_const;
}

/* Skip a balanced parenthesized argument list; cf_token_pos is just
 * past the '(', ends just past the matching ')'. */
static void skip_builtin_call_args(void) {
    uint32_t depth = 1;
    while (peek_kind() != TOK_EOF) {
        uint16_t k = g_cf.tokens[cf_token_pos++].kind;
        if (k == TOK_LPAREN) depth++;
        else if (k == TOK_RPAREN && --depth == 0) return;
    }
    cf_die((int)cur_line(), "unterminated builtin argument list");
}

/* Skip one assignment-expression worth of tokens: stops at a depth-0 ','
 * or ')'. Used to step over the unchosen __builtin_choose_expr branch. */
static void skip_const_branch_tokens(void) {
    int depth = 0;
    while (peek_kind() != TOK_EOF) {
        uint16_t tk = peek_kind();
        if (depth == 0 && (tk == TOK_COMMA || tk == TOK_RPAREN)) break;
        if (tk == TOK_LPAREN || tk == TOK_LBRACK || tk == TOK_LBRACE) depth++;
        else if (tk == TOK_RPAREN || tk == TOK_RBRACK || tk == TOK_RBRACE) {
            if (depth > 0) depth--;
        }
        cf_token_pos++;
    }
}

static bool cf_const_types_compatible(CType a, CType b) {
    if (a.base != b.base || a.ptr_depth != b.ptr_depth || a.is_array != b.is_array ||
        a.ptr_to_arr != b.ptr_to_arr || a.array_len != b.array_len ||
        a.inner_shape != b.inner_shape)
        return false;
    /* Top-level qualifiers do not affect compatibility. */
    if ((a.const_quals & ~1u) != (b.const_quals & ~1u)) return false;
    if (a.ptr_depth > 0 && a.volatile_quals != b.volatile_quals) return false;
    if (a.fn_sig != b.fn_sig) {
        if (!a.fn_sig || !b.fn_sig) return false;
        const FnSig *sa = &g_cf.fn_sigs[a.fn_sig - 1], *sb = &g_cf.fn_sigs[b.fn_sig - 1];
        if (!cf_const_types_compatible(sa->ret_type, sb->ret_type)) return false;
        if (sa->num_params != sb->num_params || sa->is_variadic != sb->is_variadic) return false;
        for (uint8_t i = 0; i < sa->num_params; i++)
            if (!cf_const_types_compatible(g_cf.param_types[sa->param_offset + i],
                                           g_cf.param_types[sb->param_offset + i]))
                return false;
    }
    return true;
}

static ConstInt parse_const_primary(bool evaluate);
static ConstInt parse_const_primary_base(bool evaluate) {
    CF_CHECK_STACK();
    Token *t = cur_tok();
    CType int_type = cf_int_type(false);
    switch (t->kind) {
    case TOK_INT: cf_token_pos++; return int_constant(t->val, int_literal_type(t));
    case TOK_CHAR: cf_token_pos++; return int_constant(t->val, char_literal_type(t));
    case TOK_KW_TRUE: cf_token_pos++; return int_constant(1, int_type);
    case TOK_KW_FALSE: case TOK_KW_NULL: cf_token_pos++; return int_constant(0, int_type);
    case TOK_KW_ALIGNOF: return int_constant(parse_alignof(), word_int_type(true));
    case TOK_KW_SIZEOF: return int_constant(parse_sizeof(), word_int_type(true));
    case TOK_FLOAT: {
        cf_token_pos++;
        CType type = t->len == TOKEN_FLOAT128 ? make_type(TY_F128) :
                     t->len == 1 ? make_type(TY_F32) :
                     t->len == TOKEN_FLOAT_LONG_DOUBLE ? long_double_type() : make_type(TY_F64);
        return fp_constant(token_float_value(t), type);
    }
    case TOK_IMAG: {
        cf_token_pos++;
        CType elem = t->len == TOKEN_FLOAT128 ? make_type(TY_F128) :
                     t->len == 1 ? make_type(TY_F32) :
                     t->len == TOKEN_FLOAT_LONG_DOUBLE ? long_double_type() : make_type(TY_F64);
        return complex_constant(0, token_float_value(t), cf_complex_type(elem));
    }
    case TOK_IDENT: {
        CfStr name = tok_name(t);
        if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_string_discriminator"))) {
            cf_token_pos++;
            if (!ptrauth_enabled()) cf_die((int)cur_line(), "'%.*s' requires pointer authentication", CF_STR_FMT(name));
            expect_tok(TOK_LPAREN, "'(' after the string discriminator builtin");
            uint64_t discriminator = ptrauth_string_discriminator(cur_line());
            expect_tok(TOK_RPAREN, "')' after the string discriminator");
            return int_constant((int64_t)discriminator, make_type(TY_U64));
        }
        if (cf_str_eq(name, CF_STR_LIT("__builtin_offsetof"))) {
            cf_token_pos++;
            expect_tok(TOK_LPAREN, "'(' after offsetof");
            return int_constant(parse_offsetof_args(), word_int_type(true));
        }
        if (cf_str_eq(name, CF_STR_LIT("__builtin_constant_p"))) {
            cf_token_pos++;
            expect_tok(TOK_LPAREN, "'(' after __builtin_constant_p");
            return int_constant(builtin_constant_p_arg(), int_type);
        }
        if (cf_str_eq(name, CF_STR_LIT("__builtin_object_size"))) {
            cf_token_pos++;
            expect_tok(TOK_LPAREN, "'(' after __builtin_object_size");
            skip_builtin_call_args();
            return int_constant(-1, word_int_type(true));
        }
        if (cf_str_eq(name, CF_STR_LIT("__builtin_bswap16")) ||
            cf_str_eq(name, CF_STR_LIT("__builtin_bswap32")) ||
            cf_str_eq(name, CF_STR_LIT("__builtin_bswap64"))) {
            int width = cf_str_eq(name, CF_STR_LIT("__builtin_bswap16")) ? 2
                      : cf_str_eq(name, CF_STR_LIT("__builtin_bswap32")) ? 4 : 8;
            cf_token_pos++;
            expect_tok(TOK_LPAREN, "'(' after byte-swap builtin");
            ConstInt v = parse_const_cond(evaluate);
            expect_tok(TOK_RPAREN, "')' after byte-swap builtin");
            uint64_t x = v.bits, r = 0;
            for (int i = 0; i < width; i++)
                r |= ((x >> (8 * i)) & 0xffu) << (8 * (width - 1 - i));
            return int_constant(r, width == 2 ? make_type(TY_U16)
                                  : width == 4 ? make_type(TY_U32) : make_type(TY_U64));
        }
        if (cf_str_eq(name, CF_STR_LIT("__builtin_clz")) || cf_str_eq(name, CF_STR_LIT("__builtin_ctz")) ||
            cf_str_eq(name, CF_STR_LIT("__builtin_clzll")) || cf_str_eq(name, CF_STR_LIT("__builtin_ctzll")) ||
            cf_str_eq(name, CF_STR_LIT("__builtin_ffs")) || cf_str_eq(name, CF_STR_LIT("__builtin_ffsl")) ||
            cf_str_eq(name, CF_STR_LIT("__builtin_ffsll"))) {
            bool leading = cf_str_eq(name, CF_STR_LIT("__builtin_clz")) ||
                           cf_str_eq(name, CF_STR_LIT("__builtin_clzll"));
            bool is_ffs = cf_str_eq(name, CF_STR_LIT("__builtin_ffs")) ||
                          cf_str_eq(name, CF_STR_LIT("__builtin_ffsl")) ||
                          cf_str_eq(name, CF_STR_LIT("__builtin_ffsll"));
            int width = cf_str_eq(name, CF_STR_LIT("__builtin_clzll")) ||
                        cf_str_eq(name, CF_STR_LIT("__builtin_ctzll")) ||
                        cf_str_eq(name, CF_STR_LIT("__builtin_ffsll")) ? 64 : 32;
            cf_token_pos++;
            expect_tok(TOK_LPAREN, "'(' after count builtin");
            ConstInt v = parse_const_cond(evaluate);
            expect_tok(TOK_RPAREN, "')' after count builtin");
            uint64_t x = width == 32 ? (uint32_t)v.bits : v.bits;
            int64_t r;
            if (is_ffs) {
                r = x ? (leading ? 0 : 0) : 0;
                if (x) {
                    int c = 0;
                    if (leading) { while (!(x & (1ull << (width - 1 - c)))) c++; r = width - c; }
                    else { while (!(x & (1ull << c))) c++; r = c + 1; }
                }
            } else if (!x) {
                r = width;
            } else if (leading) {
                int c = 0;
                while (!(x & (1ull << (width - 1 - c)))) c++;
                r = c;
            } else {
                int c = 0;
                while (!(x & (1ull << c))) c++;
                r = c;
            }
            return int_constant((uint64_t)r, int_type);
        }
        if (cf_str_eq(name, CF_STR_LIT("__builtin_expect"))) {
            cf_token_pos++;
            expect_tok(TOK_LPAREN, "'(' after __builtin_expect");
            ConstInt v = parse_const_cond(evaluate);
            expect_tok(TOK_COMMA, "',' in __builtin_expect");
            (void)parse_const_cond(evaluate);
            expect_tok(TOK_RPAREN, "')' after __builtin_expect");
            return v;
        }
        if (cf_str_eq(name, CF_STR_LIT("__builtin_choose_expr"))) {
            uint32_t line = cur_line();
            cf_token_pos++;
            expect_tok(TOK_LPAREN, "'(' after __builtin_choose_expr");
            ConstInt cond = parse_const_cond(evaluate);
            expect_tok(TOK_COMMA, "',' in __builtin_choose_expr");
            uint32_t yes_pos = cf_token_pos;
            skip_const_branch_tokens();
            expect_tok(TOK_COMMA, "',' in __builtin_choose_expr");
            uint32_t no_pos = cf_token_pos;
            skip_const_branch_tokens();
            expect_tok(TOK_RPAREN, "')' after __builtin_choose_expr");
            uint32_t end_pos = cf_token_pos;
            cf_token_pos = const_truth(cond) ? yes_pos : no_pos;
            ConstInt result = parse_const_cond(evaluate);
            cf_token_pos = end_pos;
            (void)line;
            return result;
        }
        if (cf_str_eq(name, CF_STR_LIT("__builtin_types_compatible_p"))) {
            cf_token_pos++;
            expect_tok(TOK_LPAREN, "'(' after __builtin_types_compatible_p");
            CType ta = cf_parse_type_name();
            expect_tok(TOK_COMMA, "',' in __builtin_types_compatible_p");
            CType tb = cf_parse_type_name();
            expect_tok(TOK_RPAREN, "')' after __builtin_types_compatible_p");
            return int_constant(cf_const_types_compatible(ta, tb), int_type);
        }
        if (cf_str_eq(name, CF_STR_LIT("_Generic"))) return parse_const_generic(evaluate);
        if (cf_str_eq(name, CF_STR_LIT("__extension__"))) {
            cf_token_pos++;
            return parse_const_primary(evaluate);
        }
        int e = cf_synth_find_symbol(SYM_ENUM, name);
        if (e >= 0) {
            cf_token_pos++;
            return (ConstInt){.bits = (uint64_t)s_enum_values[e], .type = int_type};
        }
        if (!evaluate) {
            /* Untaken branch (ternary/choose): identifiers need not be
             * constants (e.g. __invalid_size_argument_for_IOC). */
            cf_token_pos++;
            return int_constant(0, int_type);
        }
        if (s_array_bound_probe) {
            /* Not a constant: the caller decides whether this declarator may
             * use run-time storage (block-scope object) or must diagnose. */
            s_array_bound_vla = true;
            cf_token_pos++;
            return int_constant(0, int_type);
        }
        if (s_const_expr_in_array_bound)
            cf_die((int)t->line, "array bound must be a constant expression (a "
                                 "variable-length array is only supported for an "
                                 "automatic block-scope object)");
        cf_die((int)t->line, "non-constant identifier '%.*s' in constant expression", CF_STR_FMT(name));
        break;
    }
    case TOK_LPAREN: {
        cf_token_pos++;
        if (cf_is_type_start(cf_token_pos)) {
            CType type = cf_parse_type_name();
            expect_tok(TOK_RPAREN, "')'");
            ConstInt operand = parse_const_primary(evaluate);
            return convert_const(operand, type, evaluate, (int)t->line);
        }
        ConstInt value = parse_const_cond(evaluate);
        expect_tok(TOK_RPAREN, "')'");
        return value;
    }
    case TOK_MINUS: case TOK_PLUS: case TOK_TILDE: case TOK_BANG: {
        cf_token_pos++;
        ConstInt value = parse_const_primary(evaluate);
        if (value.is_complex) {
            if (t->kind == TOK_BANG) return int_constant(!const_truth(value), int_type);
            if (t->kind == TOK_MINUS) return complex_constant(-value.fp, -value.fp_im, value.type);
            if (t->kind == TOK_TILDE) return complex_constant(value.fp, -value.fp_im, value.type);
            return value;
        }
        CType type = usual_arith_type(value.type, int_type);
        if (t->kind == TOK_BANG) return int_constant(!const_truth(value), int_type);
        if (const_is_fp(type)) {
            if (t->kind == TOK_TILDE) cf_die((int)t->line, "invalid floating-point operand in constant expression");
            return fp_constant(t->kind == TOK_MINUS ? -value.fp : value.fp, type);
        }
        if (t->kind == TOK_MINUS) {
            if (evaluate && s_check_overflow && !ty_is_unsigned(type)) {
                unsigned width = integer_width(type);
                if (width && (int64_t)value.bits == -signed_maximum(width) - 1)
                    cf_die((int)t->line, "signed integer overflow");
            }
            value.bits = -value.bits;
        }
        if (t->kind == TOK_TILDE) value.bits = ~value.bits;
        return int_constant(value.bits, type);
    }
    default:
        cf_die((int)t->line, "expected constant expression");
    }
    return int_constant(0, int_type);
}

static void check_const_arithmetic(uint16_t op, uint64_t lhs, uint64_t rhs, CType type, int line) {
    unsigned width = integer_width(type);
    if (!width) return;
    bool unsigned_op = ty_is_unsigned(type);
    int64_t max = signed_maximum(width);
    if (op == TOK_LSHIFT || op == TOK_RSHIFT) {
        if (rhs >= width) cf_die(line, "shift count out of range");
        if (op == TOK_LSHIFT && !unsigned_op && lhs > ((uint64_t)max >> rhs))
            cf_die(line, "signed left shift out of range");
        return;
    }
    if (op == TOK_SLASH || op == TOK_PERCENT) {
        if (!rhs) cf_die(line, "division by zero");
        if (!unsigned_op && (int64_t)lhs == -max - 1 && rhs == UINT64_MAX)
            cf_die(line, "signed integer overflow");
        return;
    }
    if (unsigned_op) return;
    int64_t result;
    bool overflow;
    switch (op) {
    case TOK_PLUS:  overflow = __builtin_add_overflow((int64_t)lhs, (int64_t)rhs, &result); break;
    case TOK_MINUS: overflow = __builtin_sub_overflow((int64_t)lhs, (int64_t)rhs, &result); break;
    case TOK_STAR:  overflow = __builtin_mul_overflow((int64_t)lhs, (int64_t)rhs, &result); break;
    default: return;
    }
    if (overflow || result < -max - 1 || result > max) cf_die(line, "signed integer overflow");
}

static ConstInt const_binary(uint16_t op, ConstInt lhs, ConstInt rhs, bool evaluate, int line) {
    if (const_is_fp(lhs.type) || const_is_fp(rhs.type) || lhs.is_complex || rhs.is_complex ||
        cf_type_is_complex(lhs.type) || cf_type_is_complex(rhs.type))
        return const_fp_binary(op, lhs, rhs, line);
    bool shift = op == TOK_LSHIFT || op == TOK_RSHIFT;
    CType int_type = cf_int_type(false);
    CType type = usual_arith_type(lhs.type, shift ? int_type : rhs.type);
    bool unsigned_op = ty_is_unsigned(type);
    uint64_t l = int_constant(lhs.bits, type).bits;
    uint64_t r = shift ? rhs.bits : int_constant(rhs.bits, type).bits;
    /* AUDIT[ORANGE] C-15 (source): const_binary div/mod by 0 folds to 0 unless --overflow-checks */
    if (evaluate && s_check_overflow) check_const_arithmetic(op, l, r, type, line);
    uint64_t bits;
    switch (op) {
    case TOK_STAR: bits = l * r; break;
    case TOK_SLASH: case TOK_PERCENT:
        if (!evaluate || !r || (!unsigned_op && l == (UINT64_C(1) << 63) && r == UINT64_MAX)) bits = 0;
        else if (unsigned_op) bits = op == TOK_SLASH ? l / r : l % r;
        else bits = op == TOK_SLASH ? (int64_t)l / (int64_t)r : (int64_t)l % (int64_t)r;
        break;
    case TOK_PLUS: bits = l + r; break;
    case TOK_MINUS: bits = l - r; break;
    case TOK_LSHIFT: bits = r < 64 ? l << r : 0; break;
    case TOK_RSHIFT:
        bits = r >= 64 ? 0 : unsigned_op ? l >> r : (uint64_t)((int64_t)l >> r);
        break;
    case TOK_AMP: bits = l & r; break;
    case TOK_CARET: bits = l ^ r; break;
    case TOK_PIPE: bits = l | r; break;
    case TOK_LT: return int_constant(unsigned_op ? l < r : (int64_t)l < (int64_t)r, int_type);
    case TOK_LE: return int_constant(unsigned_op ? l <= r : (int64_t)l <= (int64_t)r, int_type);
    case TOK_GT: return int_constant(unsigned_op ? l > r : (int64_t)l > (int64_t)r, int_type);
    case TOK_GE: return int_constant(unsigned_op ? l >= r : (int64_t)l >= (int64_t)r, int_type);
    case TOK_EQ: return int_constant(l == r, int_type);
    case TOK_NE: return int_constant(l != r, int_type);
    case TOK_LAND: return int_constant(lhs.bits && rhs.bits, int_type);
    case TOK_LOR: return int_constant(lhs.bits || rhs.bits, int_type);
    default:
        cf_die((int)cur_line(), "invalid constant operator");
        return int_constant(0, int_type);
    }
    return int_constant(bits, type);
}

static ConstInt parse_const_prec(int min_prec, bool evaluate) {
    ConstInt lhs = parse_const_primary(evaluate);
    for (;;) {
        uint16_t op = peek_kind();
        int prec = binop_prec(op);
        if (prec < min_prec) return lhs;
        int line = (int)cur_line();
        cf_token_pos++;
        bool eval_rhs = evaluate && (op != TOK_LAND || const_truth(lhs)) && (op != TOK_LOR || !const_truth(lhs));
        lhs = const_binary(op, lhs, parse_const_prec(prec + 1, eval_rhs), evaluate, line);
    }
}

/* Postfix member access on a constant: `((struct tm *)0)->tm_sec` and the
 * like appear in static initializers that describe host layouts.  The value is
 * the base constant plus the member offset; the type is what callers need. */
static ConstInt parse_const_primary(bool evaluate) {
    ConstInt value = parse_const_primary_base(evaluate);
    for (;;) {
        uint16_t k = peek_kind();
        if (!evaluate) {
            /* Dead branch: consume call/subscript/inc-dec postfixes and
             * member accesses without evaluating them (`f(x)`, `a[i]`,
             * `p->f` in an untaken ternary arm). */
            if (k == TOK_LPAREN || k == TOK_LBRACK) {
                uint16_t open = k, close = k == TOK_LPAREN ? TOK_RPAREN : TOK_RBRACK;
                int depth = 0;
                do {
                    if (peek_kind() == TOK_EOF) cf_die((int)cur_line(), "unterminated postfix in constant expression");
                    if (peek_kind() == open) depth++;
                    else if (peek_kind() == close) depth--;
                    cf_token_pos++;
                } while (depth > 0);
                continue;
            }
            if (k == TOK_INC || k == TOK_DEC) { cf_token_pos++; continue; }
            if (k == TOK_DOT || k == TOK_ARROW) {
                cf_token_pos++;
                if (peek_kind() == TOK_IDENT) cf_token_pos++;
                continue;
            }
        }
        if (k != TOK_DOT && k != TOK_ARROW) break;
        bool arrow = k == TOK_ARROW;
        cf_token_pos++;
        if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected a member name");
        CfStr name = tok_name(cur_tok());
        cf_token_pos++;
        CType type = value.type;
        if (arrow) {
            if (!type.ptr_depth) cf_die((int)cur_line(), "'->' on a non-pointer");
            type = cf_deref_type(type);
        }
        if (!ty_is_struct(type)) cf_die((int)cur_line(), "member access on a non-struct");
        RecordMember member = require_field(type_record(type), name);
        value = int_constant((int64_t)((uint64_t)value.bits + member.offset),
                             member.field->type);
    }
    return value;
}

static ConstInt parse_const_cond(bool evaluate) {
    CF_CHECK_STACK();
    ConstInt condition = parse_const_prec(1, evaluate);
    if (peek_kind() != TOK_QUEST) return condition;
    cf_token_pos++;
    bool take_yes = const_truth(condition);
    int line = (int)cur_line();
    if (peek_kind() == TOK_COLON) {
        /* GNU omitted middle operand: `cond ?: alt` means cond ? cond : alt. */
        cf_token_pos++;
        ConstInt no = parse_const_cond(evaluate && !take_yes);
        CType type = usual_arith_type(condition.type, no.type);
        if (const_is_fp(type)) return convert_const(take_yes ? condition : no, type, evaluate, line);
        return int_constant(take_yes ? condition.bits : no.bits, type);
    }
    ConstInt yes = parse_const_cond(evaluate && take_yes);
    expect_tok(TOK_COLON, "':' in constant conditional expression");
    ConstInt no = parse_const_cond(evaluate && !take_yes);
    CType type = usual_arith_type(yes.type, no.type);
    if (const_is_fp(type)) return convert_const(take_yes ? yes : no, type, evaluate, line);
    return int_constant(take_yes ? yes.bits : no.bits, type);
}

int64_t cf_parse_const_expr(void) {
    int line = (int)cur_line();
    ConstInt value = parse_const_cond(true);
    if (const_is_fp(value.type)) value = convert_const(value, make_type(TY_I64), true, line);
    return (int64_t)value.bits;
}

/* ============================================================================
 * Type Specifier & Declarator Parsing
 * ============================================================================ */
/* First FuncBodyInfo for a core id (hash-indexed; the linear scan in
 * finish_call_by_name ran per call site).  Rebuilt when the body count
 * or generation changes. */
static const FuncBodyInfo *func_body_for_core(uint32_t cid) {
    if (s_func_body_index_gen != s_func_body_gen ||
        s_func_body_index_count != s_func_body_count) {
        uint32_t cap = 64;
        while (cap < s_func_body_count * 2 + 16) cap *= 2;
        free(s_func_body_index);
        s_func_body_index = calloc(cap, sizeof(*s_func_body_index));
        if (!s_func_body_index) cf_die(0, "out of memory in synth");
        s_func_body_index_cap = cap;
        for (uint32_t i = 0; i < s_func_body_count; i++) {
            uint32_t c = s_func_bodies[i].core_id;
            uint32_t at = (c * 2654435761u) & (cap - 1);
            while (s_func_body_index[at]) {
                if (s_func_bodies[s_func_body_index[at] - 1].core_id == c) break;
                at = (at + 1) & (cap - 1);
            }
            if (!s_func_body_index[at]) s_func_body_index[at] = (int32_t)i + 1;
        }
        s_func_body_index_gen = s_func_body_gen;
        s_func_body_index_count = s_func_body_count;
    }
    uint32_t at = (cid * 2654435761u) & (s_func_body_index_cap - 1);
    while (s_func_body_index[at]) {
        uint32_t bi = (uint32_t)s_func_body_index[at] - 1;
        if (s_func_bodies[bi].core_id == cid) return &s_func_bodies[bi];
        at = (at + 1) & (s_func_body_index_cap - 1);
    }
    return NULL;
}

#include "c_synth_expr.inc"
#include "c_synth_init.inc"
#include "c_synth_par.inc"
#include "c_synth_stmt.inc"
/* ============================================================================
 * Mini `addr_taken` Escape Prescan for Function Body
 * ============================================================================ */
/* Tokens allowed inside a cast's parenthesized specifier, beyond the keyword
 * set covered by cf_is_type_start: pointers and array suffixes. Nested parens
 * (function-pointer casts like `(void(*)(void))&f`) bail out to the old
 * decision -- conservative either way. */
static bool parens_are_cast(uint32_t close) {
    /* Walk back to the matching '('. */
    uint32_t open = close;
    int depth = 0, steps = 0;
    for (;;) {
        if (open == 0 || steps++ > 8192) return false;
        uint16_t k = g_cf.tokens[open].kind;
        if (k == TOK_RPAREN) depth++;
        else if (k == TOK_LPAREN) {
            depth--;
            if (depth == 0) break;
        }
        open--;
    }
    if (open + 1 >= close) return false;
    /* Everything between the parens must look like a type: specifiers via
     * cf_is_type_start (keywords or typedefs), pointers, array suffixes, and
     * struct/union/enum tags.  Balanced nested groups are allowed after a
     * typeof-like keyword (`(typeof(x) *)&p`, `(typeof(&x))p`) or a
     * declarator star (`(void (*)(void))&f`): their contents are skipped. */
    int nest = 0;
    for (uint32_t i = open + 1; i < close; i++) {
        uint16_t k = g_cf.tokens[i].kind;
        if (k == TOK_LPAREN) {
            if (nest > 0) { nest++; continue; }
            const Token *pv = &g_cf.tokens[i - 1];
            bool after_typeof = pv->kind == TOK_KW_ALIGNOF ||
                tok_is_ident_eq(pv, CF_STR_LIT("typeof")) ||
                tok_is_ident_eq(pv, CF_STR_LIT("__typeof__")) ||
                tok_is_ident_eq(pv, CF_STR_LIT("__typeof")) ||
                tok_is_ident_eq(pv, CF_STR_LIT("__typeof_unqual__")) ||
                tok_is_ident_eq(pv, CF_STR_LIT("_Generic")) ||
                tok_is_ident_eq(pv, CF_STR_LIT("__alignof__")) ||
                tok_is_ident_eq(pv, CF_STR_LIT("_Alignof"));
            if (pv->kind == TOK_STAR || after_typeof) { nest = 1; continue; }
            return false;
        }
        if (k == TOK_RPAREN) { nest--; continue; }
        if (nest > 0) continue;
        if (cf_is_type_start(i)) continue;
        if (k == TOK_STAR || k == TOK_LBRACK || k == TOK_RBRACK ||
            k == TOK_INT) continue;
        if (k == TOK_IDENT && i > open + 1 &&
            (g_cf.tokens[i - 1].kind == TOK_KW_STRUCT ||
             g_cf.tokens[i - 1].kind == TOK_KW_UNION ||
             g_cf.tokens[i - 1].kind == TOK_KW_ENUM)) continue;
        return false;
    }
    return nest == 0;
}

/* Mark identifiers used inside inline-asm operands whose constraint contains
 * 'm' as escaped, so they are allocated on the stack: a memory constraint
 * needs the operand's address, not its value (GCC forces such operands to
 * memory too). */
static void prescan_asm_memory_operands(const FuncBodyInfo *body) {
    uint32_t p = body->body_tok + 1;
    uint32_t end = body->body_end;
    while (p < end) {
        const Token *t = &g_cf.tokens[p];
        bool is_asm = tok_is_ident_eq(t, CF_STR_LIT("__asm__")) ||
                       tok_is_ident_eq(t, CF_STR_LIT("__asm")) ||
                       tok_is_ident_eq(t, CF_STR_LIT("asm"));
        if (!is_asm) { p++; continue; }
        uint32_t q = p + 1;
        while (q < end) {
            const Token *mt = &g_cf.tokens[q];
            if (mt->kind == TOK_KW_VOLATILE || mt->kind == TOK_KW_GOTO ||
                mt->kind == TOK_KW_INLINE ||
                tok_is_ident_eq(mt, CF_STR_LIT("__volatile__")) ||
                tok_is_ident_eq(mt, CF_STR_LIT("__volatile")) ||
                tok_is_ident_eq(mt, CF_STR_LIT("inline")) ||
                tok_is_ident_eq(mt, CF_STR_LIT("__inline__")) ||
                tok_is_ident_eq(mt, CF_STR_LIT("__inline"))) q++;
            else break;
        }
        if (q >= end || g_cf.tokens[q].kind != TOK_LPAREN) { p++; continue; }
        q++;
        while (q < end && (g_cf.tokens[q].kind == TOK_STR ||
                            g_cf.tokens[q].kind == TOK_META_STR)) q++;
        while (q < end && g_cf.tokens[q].kind == TOK_COLON) {
            q++;
            while (q < end && (g_cf.tokens[q].kind == TOK_STR ||
                                g_cf.tokens[q].kind == TOK_META_STR ||
                                g_cf.tokens[q].kind == TOK_LBRACK)) {
                if (g_cf.tokens[q].kind == TOK_LBRACK) {
                    while (q < end && g_cf.tokens[q].kind != TOK_RBRACK) q++;
                    if (q < end) q++;
                }
                if (q >= end || (g_cf.tokens[q].kind != TOK_STR &&
                                  g_cf.tokens[q].kind != TOK_META_STR)) break;
                CfStr cons = cf_c_metadata_text(&g_cf.tokens[q]);
                q++;
                if (q >= end || g_cf.tokens[q].kind != TOK_LPAREN) break;
                bool has_m = false;
                for (size_t k = 0; k < cons.len; k++) {
                    char ch = cons.ptr[k];
                    if (ch == 'm') has_m = true;
                    else if (ch == 'r' || ch == 'q' || ch == 'g' || ch == 'l') { has_m = false; break; }
                }
                int depth = 0;
                while (q < end) {
                    uint16_t kk = g_cf.tokens[q].kind;
                    if (kk == TOK_LPAREN) depth++;
                    else if (kk == TOK_RPAREN) {
                        depth--;
                        if (depth == 0) { q++; break; }
                    } else if (has_m && kk == TOK_IDENT) {
                        record_escaped_name(tok_name(&g_cf.tokens[q]));
                    }
                    q++;
                }
                if (q < end && g_cf.tokens[q].kind == TOK_COMMA) { q++; continue; }
                break;
            }
            if (q >= end || (g_cf.tokens[q].kind != TOK_COLON &&
                              g_cf.tokens[q].kind != TOK_RPAREN))
                break;
        }
        p = q > p ? q : p + 1;
    }
}

static void prescan_escaped_locals(const FuncBodyInfo *body) {
    reset_escaped_names();
    prescan_asm_memory_operands(body);
    for (uint32_t p = body->body_tok + 1; p < body->body_end; p++) {
        uint16_t k = g_cf.tokens[p].kind;
        if (tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("__builtin_alloca")) &&
            g_cf.tokens[p + 1].kind == TOK_LPAREN) s_cur_core->dynamic_stack = true;
        else if (k == TOK_AMP) {
            /* Unary '&ident' or '&(ident)' / '&((ident))': check predecessor
             * isn't an expression end. A preceding ')' is *either* binary
             * `(expr) & x` *or* a cast like `(void *)&x`; decide by whether the
             * parens enclose a type.  The parenthesized forms matter because
             * macro expansions routinely produce `&(B)`. */
            uint16_t prev = g_cf.tokens[p - 1].kind;
            bool is_unary = (prev != TOK_IDENT && prev != TOK_INT && prev != TOK_CHAR &&
                             prev != TOK_FLOAT && prev != TOK_RBRACK);
            if (prev == TOK_RPAREN) is_unary = parens_are_cast(p - 1);
            if (is_unary) {
                uint32_t q = p + 1, open = 0;
                while (g_cf.tokens[q].kind == TOK_LPAREN) { open++; q++; }
                if (g_cf.tokens[q].kind == TOK_IDENT) {
                    bool wrapped = true;
                    for (uint32_t k = 0; k < open; k++) {
                        if (g_cf.tokens[q + 1 + k].kind != TOK_RPAREN) { wrapped = false; break; }
                    }
                    if (wrapped) record_escaped_name(tok_name(&g_cf.tokens[q]));
                }
            }
        }
    }
}

/* ============================================================================
 * Two-Pass Top-Level Translation Unit Synthesizer
 * ============================================================================ */
static void record_glob_init(uint32_t off, uint8_t mk, int64_t val) {
    bool object = (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0;
    uint32_t width = cf_mem_width(mk);
    /* The object writer groups initializers by aligned 8-byte words. */
    if (object && (off & 7u) + width > 8) {
        for (uint32_t i = 0; i < width; i++) {
            uint8_t byte = (uint8_t)((uint64_t)val >> (8 * i));
            cf_record_global_initializer((GlobalInit){off + i, MEM_U8, INIT_VALUE, 0, byte, 0});
        }
        return;
    }
    cf_record_global_initializer((GlobalInit){off, mk, INIT_VALUE, 0, val, 0});
}

static int64_t parse_const_val_for_type(CType ty);

static void parse_global_bitfield(uint32_t off, const StructField *field) {
    int line = (int)cur_line();
    ConstInt value = parse_const_cond(true);
    if (const_is_fp(value.type)) value = convert_const(value, field->type, true, line);
    unsigned width = field->bit_size - 1, shift = field->bit_shift;
    if (s_check_overflow && width && field->type.base != TY_BOOL && !ty_is_unsigned(field->type))
        check_const_signed_range(value, width, line);
    uint64_t val = field->type.base == TY_BOOL ? value.bits != 0 : value.bits;
    while (width) {
        unsigned count = 8 - shift;
        if (count > width) count = width;
        uint8_t mask = (uint8_t)(bit_mask(count) << shift);
        uint8_t bits = (uint8_t)((val << shift) & mask);
        cf_record_global_initializer((GlobalInit){off++, MEM_U8, INIT_MASKED_BYTE, mask, bits, 0});
        val >>= count;
        width -= count;
        shift = 0;
    }
}

/* Assign storage after the enclosing initializer has established its size. */
static uint16_t defer_static_literal(void) {
    if (s_cur_core) cf_die((int)cur_line(), "block-scope compound literal is not a static initializer");
    if (g_cf.global_count >= MAX_GLOBALS) cf_die((int)cur_line(), "too many global variables");
    cf_token_pos++;
    CType type = cf_parse_type_name();
    expect_tok(TOK_RPAREN, "')' before compound literal initializer");
    uint16_t id = (uint16_t)g_cf.global_count++;
    GlobalVar *var = &g_cf.globals[id];
    memset(var, 0, sizeof(*var));
    var->is_static = var->has_init = 1;
    var->type = type;
    var->data_off = cf_token_pos;
    s_static_literals[s_static_literal_count++] = id;
    uint32_t depth = 0;
    do {
        uint16_t k = peek_kind();
        if (k == TOK_EOF) cf_die((int)cur_line(), "unterminated compound literal initializer");
        if (k == TOK_LBRACE) depth++;
        if (k == TOK_RBRACE) depth--;
        cf_token_pos++;
    } while (depth);
    return id;
}

static bool has_static_conditional(void) {
    unsigned depth = 0;
    for (uint32_t p = cf_token_pos; p < g_cf.tok_count; p++) {
        uint16_t k = g_cf.tokens[p].kind;
        if (!depth) {
            if (k == TOK_QUEST) return true;
            if (k == TOK_COMMA || k == TOK_SEMI || k == TOK_COLON || k == TOK_EOF) break;
        }
        if (k == TOK_LPAREN || k == TOK_LBRACK || k == TOK_LBRACE) depth++;
        else if (k == TOK_RPAREN || k == TOK_RBRACK || k == TOK_RBRACE) {
            if (!depth) break;
            depth--;
        }
    }
    return false;
}

static bool parse_static_address(GlobalInit *init, CType *type, bool addressed, bool unary, bool evaluate) {
    CF_CHECK_STACK();
    uint32_t start = cf_token_pos;
    if (!unary && !addressed && has_static_conditional()) {
        bool take_yes = const_truth(parse_const_prec(1, evaluate));
        expect_tok(TOK_QUEST, "'?' in constant conditional expression");
        GlobalInit yes = *init, no = *init;
        CType yes_type = {0}, no_type = {0};
        uint32_t yes_start = cf_token_pos;
        if (!parse_static_address(&yes, &yes_type, false, false, evaluate && take_yes))
            yes.val = (int64_t)parse_const_cond(evaluate && take_yes).bits;
        else if (!yes.sym_kind && peek_kind() != TOK_COLON) {
            /* Numeric yes-branch remnant (`(0 ? 0 : 5) + 1`): the paren
             * branch handed back for a binary continuation, which only
             * the const parser can consume; rewind and reparse so the
             * ':' check below sees the real terminator. */
            cf_token_pos = yes_start;
            yes.val = (int64_t)parse_const_cond(evaluate && take_yes).bits;
        }
        expect_tok(TOK_COLON, "':' in constant conditional expression");
        if (!parse_static_address(&no, &no_type, false, false, evaluate && !take_yes))
            no.val = (int64_t)parse_const_cond(evaluate && !take_yes).bits;
        *init = take_yes ? yes : no;
        *type = take_yes ? yes_type : no_type;
        return true;
    } else if (peek_kind() == TOK_LPAREN && !is_compound_literal(cf_token_pos)) {
        cf_token_pos++;
        if (cf_is_type_start(cf_token_pos)) {
            CType cast = cf_parse_type_name();
            expect_tok(TOK_RPAREN, "')' after constant pointer cast");
            /* Integer casts in the chain are transparent: (void *)(unsigned
             * long)&f is the address of f through an integer hop. */
            if (!parse_static_address(init, type, false, true, evaluate)) goto no_address;
            if (!cast.ptr_depth && !integer_width(cast) && !cast.is_array) goto no_address;
            *type = cast;
        } else {
            if (!parse_static_address(init, type, addressed, false, evaluate)) goto no_address;
            /* A symbol-less numeric result (parenthesized conditional) is
             * handed back to the caller's constant-parser rewind when a
             * binary operator follows, instead of demanding ')' here. */
            if (init->sym_kind || peek_kind() == TOK_RPAREN)
                expect_tok(TOK_RPAREN, "')' after constant address");
            else
                return true;
            /* Postfix member/subscript on the grouped lvalue:
             * `&((obj.field).member)`, `(obj).member`. */
            if (init->sym_kind && (peek_kind() == TOK_DOT || peek_kind() == TOK_LBRACK)) {
                CType ot = addressed ? cf_deref_type(*type) : *type;
                uint32_t add = parse_subobject_offset(&ot, false);
                init->val += add;
                *type = addressed ? addr_of_type(ot) : ot;
            }
        }
    } else if (peek_kind() == TOK_AMP && !addressed) {
        cf_token_pos++;
        if (!parse_static_address(init, type, true, true, evaluate)) goto no_address;
    } else {
        CType object = {0};
        if (peek_kind() == TOK_LAND) {
            if (g_cf.target_arch == ARCH_JVM)
                cf_die((int)cur_line(),
                       "a static initializer cannot hold a label address on this target; "
                       "use a local array");
            init->sym_kind = INIT_LABEL;
            init->sym_id = parse_label_address();
            *type = addr_of_type(make_type(TY_VOID));
        } else if (is_string_token(cur_tok())) {
            init->sym_kind = INIT_STRING;
            init->val = string_pool_offset(cur_tok());
            object = string_element_type(cur_tok());
            cf_decl_apply_dims(&object, cur_tok()->len + 1u);
            cf_token_pos++;
        } else if (is_compound_literal(cf_token_pos)) {
            init->sym_kind = INIT_GLOBAL;
            init->sym_id = defer_static_literal();
            object = g_cf.globals[init->sym_id].type;
        } else if (peek_kind() == TOK_IDENT) {
            CfStr name = tok_name(cur_tok());
            int local = cf_synth_find_local(name);
            int id = local >= 0 ? s_locals[local].global_idx : cf_synth_find_symbol(SYM_GLOBAL, name);
            if (local >= 0 && id < 0) goto no_address;
            /* `name(...)` is a call, not an address constant (dead ternary
             * arms in const contexts contain calls to real functions). */
            if (g_cf.tokens[cf_token_pos + 1].kind == TOK_LPAREN) goto no_address;
            if (id >= 0) {
                cf_token_pos++;
                if (g_cf.globals[id].thread_local)
                    cf_die((int)cur_line(), "thread-local address is not a constant initializer");
                init->sym_kind = INIT_GLOBAL;
                init->sym_id = (uint16_t)id;
                object = g_cf.globals[id].type;
                init->val = parse_subobject_offset(&object, false);
            } else if ((id = cf_synth_find_symbol(SYM_CORE, name)) >= 0) {
                cf_token_pos++;
                init->sym_kind = INIT_CORE;
                init->sym_id = (uint16_t)id;
            } else if ((id = cf_synth_find_symbol(SYM_EXTERN, name)) >= 0) {
                cf_token_pos++;
                if (g_cf.externs[id].thread_local)
                    cf_die((int)cur_line(), "thread-local address is not a constant initializer");
                init->sym_kind = INIT_EXTERN;
                init->sym_id = (uint16_t)id;
                if (g_cf.externs[id].is_var) {
                    object = g_cf.externs[id].ret_type;
                    init->val = parse_subobject_offset(&object, false);
                }
            }
        }
        if (!init->sym_kind) goto no_address;
        if (addressed && object.base) *type = addr_of_type(object);
        else if (object.is_array && !object.ptr_to_arr) *type = cf_ptr_to(object);
    }
    /* Pointer +/- only applies when a symbol/string was parsed.  A numeric
     * conditional with no symbol (`(c ? 0 : 0) - 1`) is left for the caller's
     * constant-parser rewind instead of dying here. */
    while (!unary && init->sym_kind && (peek_kind() == TOK_PLUS || peek_kind() == TOK_MINUS)) {
        uint16_t op = peek_kind();
        if (addressed)
            cf_die((int)cur_line(), "constant pointer arithmetic requires an object pointer");
        /* Pointer arithmetic scales by the pointee; an integer cast of an
         * address (`(unsigned long)&init_stack + N`) is byte arithmetic. */
        uint32_t scale;
        if (type->ptr_depth) scale = (uint32_t)cf_type_size(cf_deref_type(*type));
        else if (integer_width(*type) || type->fn_sig) scale = 1;
        else cf_die((int)cur_line(), "constant pointer arithmetic requires an object pointer");
        cf_token_pos++;
        uint64_t delta = parse_const_prec(binop_prec(op) + 1, true).bits;
        delta *= scale;
        init->val = (int64_t)((uint64_t)init->val + (op == TOK_MINUS ? -delta : delta));
    }
    return true;

no_address:
    cf_token_pos = start;
    return false;
}

static void parse_glob_scalar_init(uint32_t off, CType ty) {
    uint8_t addr_mk = ((ty.fn_sig || ty.ptr_depth) && cf_target_int16()) ? MEM_U16
                    : ((ty.fn_sig || ty.ptr_depth) && cf_target_ilp32()) ? MEM_U32 : MEM_I64;
    GlobalInit init = {.data_off = off, .mem_kind = addr_mk};
    CType address_type = {0};
    uint32_t init_start = cf_token_pos;
    if ((ty.fn_sig || ty.ptr_depth || integer_width(ty) > 0) &&
        parse_static_address(&init, &address_type, false, false, true)) {
        /* A symbol-less result is a plain numeric constant (possibly a
         * parenthesized conditional, possibly the operand of a further
         * binary operator like `(c ? a : b) >> n`): hand the whole
         * expression to the constant parser so it is recorded with the
         * destination type's mem kind, not the pointer width in addr_mk.
         * When the widths already agree and no binary operator follows,
         * the parsed value (which may come from a string branch the
         * constant parser cannot replay) is recorded directly. */
        if (!init.sym_kind) {
            uint8_t dst_mk = type_to_mem_kind(ty);
            if (binop_prec(peek_kind()) > 0 || cf_mem_width(dst_mk) != cf_mem_width(addr_mk)) {
                cf_token_pos = init_start;
                int64_t val = parse_const_val_for_type(ty);
                record_glob_init(off, dst_mk, val);
                return;
            }
            init.mem_kind = dst_mk;
        }
        cf_record_global_initializer(init);
        return;
    }
    if (cf_type_is_complex(ty)) {
        int line = (int)cur_line();
        ConstInt value = convert_const(parse_const_cond(true), ty, true, line);
        CType elem = cf_complex_element(ty);
        uint32_t esz = cf_type_size(elem);
        long double parts[2] = {value.fp, value.fp_im};
        for (int k = 0; k < 2; k++) {
            if (ty_is_f32(elem)) {
                float f = (float)parts[k];
                uint32_t bits = 0;
                memcpy(&bits, &f, sizeof(bits));
                record_glob_init(off + (uint32_t)k * esz, MEM_F32, bits);
            } else if (ty_is_quad(elem)) {
                int64_t bits[2] = {0, 0};
                cf_pack_extended(bits, parts[k]);
                record_glob_init(off + (uint32_t)k * esz, MEM_I64, bits[0]);
                record_glob_init(off + (uint32_t)k * esz + 8, esz == 12 ? MEM_U32 : MEM_I64, bits[1]);
            } else {
                double d = (double)parts[k];
                int64_t bits = 0;
                memcpy(&bits, &d, sizeof(bits));
                record_glob_init(off + (uint32_t)k * esz, MEM_F64, bits);
            }
        }
        return;
    }
    if (ty_is_quad(ty)) {
        int line = (int)cur_line();
        long double value = convert_const(parse_const_cond(true), ty, true, line).fp;
        int64_t bits[2] = {0, 0};
        cf_pack_extended(bits, value);
        record_glob_init(off, MEM_I64, bits[0]);
        record_glob_init(off + 8, cf_type_size(ty) == 12 ? MEM_U32 : MEM_I64, bits[1]);
        return;
    }
    int64_t val = parse_const_val_for_type(ty);
    record_glob_init(off, type_to_mem_kind(ty), val);
}

/* After an excess initializer element, discard tokens up to the closing brace
 * of the current initializer list. */
static void skip_initializer_excess(void) {
    int depth = 0;
    while (peek_kind() != TOK_EOF) {
        uint16_t k = peek_kind();
        if (k == TOK_LPAREN || k == TOK_LBRACK || k == TOK_LBRACE) depth++;
        else if (k == TOK_RPAREN || k == TOK_RBRACK) { if (depth) depth--; }
        else if (k == TOK_RBRACE) { if (!depth) return; depth--; }
        cf_token_pos++;
    }
}

static uint32_t parse_glob_init_into(uint32_t data_off, CType *ty, bool standalone) {
    CF_CHECK_STACK();
    bool flexible = standalone && ty_is_struct(*ty);
    uint32_t extent = 0;
    /* Peel redundant grouping around the literal, e.g. ((T){...}); the
     * matching ')' is consumed once the initializer is done. */
    uint32_t grouped = 0;
    while (ty_is_struct(*ty) &&
           g_cf.tokens[cf_token_pos + grouped].kind == TOK_LPAREN &&
           g_cf.tokens[cf_token_pos + grouped + 1].kind == TOK_LPAREN &&
           !cf_is_type_start(cf_token_pos + grouped + 1) &&
           is_compound_literal(cf_token_pos + grouped + 1))
        grouped++;
    cf_token_pos += grouped;
    if (ty_is_struct(*ty) && is_compound_literal(cf_token_pos)) {
        cf_token_pos++;
        CType literal = cf_parse_type_name();
        expect_tok(TOK_RPAREN, "')' before record literal initializer");
        if (!ty_is_struct(literal) || literal.base != ty->base)
            cf_die((int)cur_line(), "record initializer has a different type from its object");
        flexible = false;
    }
    const Token *string = array_init_string(*ty);
    if (string) {
        consume_array_init_string(string);
        CType element = cf_array_element(*ty);
        uint32_t count = string->len + 1u, unit = cf_type_size(element);
        if (!ty->array_len) ty->array_len = count;
        for (uint32_t i = 0; i < count && i < ty->array_len; i++)
            record_glob_init(data_off + i * unit, type_to_mem_kind(element), string_unit(string, i));
    } else if (peek_kind() == TOK_LBRACE && cf_type_is_complex(*ty)) {
        /* A braced initializer for a complex object is a scalar initializer:
         * it fills the whole object and any further elements are excess
         * (C99 6.7.8p10), as GCC treats them. */
        cf_token_pos++;
        parse_glob_scalar_init(data_off, *ty);
        if (peek_kind() == TOK_COMMA) { cf_token_pos++; skip_initializer_excess(); }
        expect_tok(TOK_RBRACE, "'}' after complex initializer");
    } else if (peek_kind() == TOK_LBRACE && (is_init_array(*ty) || ty_is_struct(*ty))) {
        InitCursor cursor = open_init_cursor(*ty, data_off);
        cursor.allow_flexible = flexible;
        cf_token_pos++;
        while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
            InitSlot slot = init_next_slot(&cursor);
            if (peek_kind() != TOK_LBRACE) {
                CType value = make_type(TY_VOID);
                if ((is_init_array(slot.type) || ty_is_struct(slot.type)) && is_grouped_compound_literal(cf_token_pos)) {
                    uint32_t saved = cf_token_pos;
                    while (g_cf.tokens[cf_token_pos].kind == TOK_LPAREN &&
                           g_cf.tokens[cf_token_pos + 1].kind == TOK_LPAREN &&
                           !cf_is_type_start(cf_token_pos + 1))
                        cf_token_pos++;
                    cf_token_pos++; /* the literal's '(' */
                    value = cf_parse_type_name();
                    cf_token_pos = saved;
                }
                slot = init_elide_braces(&cursor, slot, value);
            }
            bool bitfield = slot.field && slot.field->bit_size;
            uint32_t size = bitfield ? (slot.field->bit_shift + slot.field->bit_size + 6u) / 8u
                                     : cf_type_size(slot.type);
            uint64_t last = (uint64_t)slot.offset + (uint64_t)slot.repeat * slot.stride;
            if (last + size > DATA_ARENA_SIZE)
                cf_die((int)cur_line(), "global data arena overflow");
            uint32_t start = g_cf.global_init_count;
            if (bitfield) parse_global_bitfield(slot.offset, slot.field);
            else size = parse_glob_init_into(slot.offset, &slot.type, false);
            if (last + size > DATA_ARENA_SIZE)
                cf_die((int)cur_line(), "global data arena overflow");
            if (flexible && last + size - data_off > extent)
                extent = (uint32_t)(last + size - data_off);
            uint32_t end = g_cf.global_init_count;
            for (uint32_t i = 1; i <= slot.repeat; i++) {
                for (uint32_t j = start; j < end; j++) {
                    GlobalInit init = g_cf.global_inits[j];
                    init.data_off += i * slot.stride;
                    if (init.sym_kind == INIT_VALUE) record_glob_init(init.data_off, init.mem_kind, init.val);
                    else cf_record_global_initializer(init);
                }
            }
            if (peek_kind() != TOK_COMMA) break;
            cf_token_pos++;
        }
        expect_tok(TOK_RBRACE, "'}'");
        close_init_cursor();
        if (is_init_array(*ty) && !ty->array_len) ty->array_len = cursor.count;
    } else if (peek_kind() == TOK_LBRACE) {
        cf_token_pos++;
        parse_glob_scalar_init(data_off, *ty);
        if (peek_kind() == TOK_COMMA) cf_token_pos++;
        expect_tok(TOK_RBRACE, "'}' after scalar initializer");
    } else {
        parse_glob_scalar_init(data_off, *ty);
    }
    while (grouped--) expect_tok(TOK_RPAREN, "')' after record literal initializer");
    uint32_t nominal = cf_type_size(*ty);
    return extent > nominal ? extent : nominal;
}

static int64_t parse_const_val_for_type(CType ty) {
    int line = (int)cur_line();
    ConstInt value = convert_const(parse_const_cond(true), ty, true, line);
    if (ty_is_f32(ty)) {
        float fv = (float)value.fp;
        uint32_t bits = 0;
        memcpy(&bits, &fv, 4);
        return (int64_t)(uint64_t)bits;
    }
    if (ty_is_float(ty)) {
        double dv = (double)value.fp;
        int64_t bits = 0;
        memcpy(&bits, &dv, 8);
        return bits;
    }
    return (int64_t)value.bits;
}

static void retain_body(uint16_t index, uint16_t *queue, uint32_t *count) {
    if (index == UINT16_MAX || s_func_bodies[index].reachable) return;
    s_func_bodies[index].reachable = true;
    queue[(*count)++] = index;
}

static CF_SCRATCH(uint16_t, s_object_by_core, MAX_CORES);
/* Direct-reference counts per core from find_object_bodies' retained-body
 * token scan (conservative: mentions, not just calls).  Used to synth-
 * inline sole-callsite static definitions. */
static uint16_t s_callsite_count[MAX_CORES];

uint16_t cf_synth_callsite_count(int32_t cid) {
    return (cid >= 0 && (uint32_t)cid < MAX_CORES) ? s_callsite_count[cid] : 0;
}
static CF_SCRATCH(uint16_t, s_object_queue, MAX_CORES);

static CF_NOINLINE void find_object_bodies(void) {
    uint64_t static_names[256] = {0};
    uint32_t count = 0;
    memset(s_object_by_core, 0xff, MAX_CORES * sizeof(*s_object_by_core));
    memset(s_callsite_count, 0, sizeof(s_callsite_count));
    /* Retention is recomputed over all bodies present (a batch-template
     * child inherits template bodies whose reachable was set by the
     * parent's scan; in a fresh compile registration left it false). */
    for (uint32_t i = 0; i < s_func_body_count; i++) s_func_bodies[i].reachable = false;
    for (uint32_t i = 0; i < s_func_body_count; i++) {
        FuncBodyInfo *body = &s_func_bodies[i];
        s_object_by_core[body->core_id] = (uint16_t)i;
        /* A linked ELF runtime has a closed set of imports. Treat its other
         * exports like static helpers before they fill the node arena. */
        const IPCore *core = &g_cf.cores[body->core_id];
        bool exported = g_cf.runtime_roots ? cf_function_gc_is_explicit_root(core->name)
                                           : (!core->is_static && !core->extern_inline);
        if (exported || (int32_t)body->core_id == g_cf.main_core_id) {
            retain_body((uint16_t)i, s_object_queue, &count);
            continue;
        }
        /* Retain definitions with static locals as their initialization also
         * emits data and may refer to other internal symbols.  Inline
         * definitions are exempt: GCC discards unreferenced static inline
         * bodies entirely (retaining init_completion here pulled an
         * undefined __init_swait_queue_head reference into the vDSO link). */
        if (!g_cf.cores[body->core_id].inline_hint) {
            for (uint32_t j = body->body_tok; j < body->body_end; j++) {
                if (g_cf.tokens[j].kind == TOK_KW_STATIC) {
                    retain_body((uint16_t)i, s_object_queue, &count);
                    break;
                }
            }
        }
        if (!body->reachable) {
            CfStr name = symbol_name(SYM_CORE, body->core_id);
            static_names[(uint8_t)name.ptr[0]] |= UINT64_C(1) << (name.len % 64);
        }
    }
    for (uint32_t i = 0; i < g_cf.global_init_count; i++) {
        const GlobalInit *init = &g_cf.global_inits[i];
        if (init->sym_kind == INIT_CORE) retain_body(s_object_by_core[init->sym_id], s_object_queue, &count);
        else if (init->sym_kind == INIT_EXTERN) {
            /* Bind-to-core conversion runs after body synthesis: retain a
             * static definition this initializer will bind to, or the
             * compact prune below discards its body. */
            if (init->sym_id >= g_cf.extern_count) {
                fprintf(stderr, "[badinit kind=%u id=%u off=%u extn=%u]\n", init->sym_kind, init->sym_id, init->data_off, g_cf.extern_count);
                continue;
            }
            int cid = cf_synth_find_symbol(SYM_CORE, symbol_name(SYM_EXTERN, init->sym_id));
            if (cid >= 0) retain_body(s_object_by_core[cid], s_object_queue, &count);
        }
    }
    /* Alias attributes (the syscall-wrapper __alias stubs) reference their
     * targets by name only: retain those definitions too. */
    for (uint32_t i = 0; i < g_cf.fs_alias_count; i++) {
        CfStr target = cf_str_cstr(g_cf.str_pool + g_cf.fs_aliases[i].target_off);
        int cid = cf_synth_find_symbol(SYM_CORE, target);
        if (cid >= 0) retain_body(s_object_by_core[cid], s_object_queue, &count);
    }
    /* A matching identifier is enough to retain an internal definition. This
     * includes taking its address as well as a direct call. */
    for (uint32_t i = 0; i < count && count < s_func_body_count; i++) {
        const FuncBodyInfo *body = &s_func_bodies[s_object_queue[i]];
        for (uint32_t j = body->body_tok; j < body->body_end; j++) {
            const Token *token = &g_cf.tokens[j];
            if (token->kind != TOK_IDENT) continue;
            CfStr name = tok_name(token);
            /* Most names cannot refer to an unvisited static definition. */
            if (!(static_names[(uint8_t)name.ptr[0]] & (UINT64_C(1) << (name.len % 64)))) continue;
            int cid = cf_synth_find_symbol(SYM_CORE, name);
            if (cid >= 0) {
                if (s_callsite_count[cid] < UINT16_MAX) s_callsite_count[cid]++;
                retain_body(s_object_by_core[cid], s_object_queue, &count);
            }
        }
    }
}

/* Keep 16-bit wire indexes local to each function until it is loaded into a
 * batch. Calls, labels and native relocations keep their translation-unit IDs. */
static void save_object_ir(FuncBodyInfo *body) {
#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
    uint32_t body_index = (uint32_t)(body - s_func_bodies);
    cf_arm64_object_pipeline_body(body_index, g_cf.node_count);
#endif
    size_t required = s_object_ir_used + g_cf.node_count;
    if (required > s_object_ir_capacity) {
        size_t capacity = s_object_ir_capacity ? s_object_ir_capacity * 2 : 4096;
        while (capacity < required) capacity *= 2;
        if (capacity > SIZE_MAX / sizeof(*s_object_ir)) cf_die(0, "object netlist overflow");
        Node *nodes = realloc(s_object_ir, capacity * sizeof(*nodes));
        if (!nodes) cf_die(0, "cannot save object netlist");
        s_object_ir = nodes;
        s_object_ir_capacity = capacity;
    }
    if (CF_DEBUG) cf_debug_save(s_object_ir_used);
    body->ir_offset = s_object_ir_used;
    body->ir_count = g_cf.node_count;
    memcpy(s_object_ir + s_object_ir_used, g_cf.nodes, g_cf.node_count * sizeof(*g_cf.nodes));
    s_object_ir_used = required;
    g_cf.node_count = 0;
}

/* Park a synthesized core that has no FuncBodyInfo (an init chunk) in the
 * saved-IR window so batched codegen emits it like an ordinary body. */
static void save_synthetic_body(int core_id) {
    FuncBodyInfo *ib = &s_func_bodies[s_func_body_count++];
    memset(ib, 0, sizeof(*ib));
    ib->core_id = core_id;
    ib->reachable = true;
    save_object_ir(ib);
}

#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
void cf_seek_object_batch(uint32_t start) {
    s_object_ir_next = start;
    s_object_ir_limit = 0;
    s_object_batches_loaded = 0;
    g_cf.partial_object_ir = cf_batches_object_ir();
}
#endif

bool cf_load_object_batch(void) {
    uint32_t limit = s_object_ir_limit ? s_object_ir_limit : s_func_body_count;
    while (s_object_ir_next < limit && !s_func_bodies[s_object_ir_next].ir_count)
        s_object_ir_next++;
    if (s_object_ir_next == limit) return false;

    for (uint32_t c = 0; c < g_cf.core_count; c++)
        g_cf.cores[c].start_node = g_cf.cores[c].end_node = 0;
    g_cf.node_count = 0;
    for (; s_object_ir_next < limit; s_object_ir_next++) {
        const FuncBodyInfo *body = &s_func_bodies[s_object_ir_next];
        if (!body->ir_count) continue;
        uint32_t start = g_cf.node_count, end = start + body->ir_count;
        if (end > MAX_NODES) break;
        IPCore *core = &g_cf.cores[body->core_id];
        if (CF_DEBUG) cf_debug_load(body->ir_offset, start, body->ir_count);
        core->start_node = start;
        core->end_node = end;
        for (uint32_t i = 0; i < body->ir_count; i++) {
            Node node = s_object_ir[body->ir_offset + i];
            if (node.in0 != WIRE_NONE) node.in0 += (uint16_t)start;
            if (node.in1 != WIRE_NONE) node.in1 += (uint16_t)start;
            if (node.in2 != WIRE_NONE) node.in2 += (uint16_t)start;
            g_cf.nodes[start + i] = node;
        }
        g_cf.node_count = end;
    }
    while (s_object_ir_next < limit && !s_func_bodies[s_object_ir_next].ir_count)
        s_object_ir_next++;
    g_cf.partial_object_ir = s_object_batches_loaded != 0 ||
                             s_object_ir_next != limit || s_object_ir_limit != 0;
    s_object_batches_loaded++;
    return true;
}

static void reset_synthesis(void) {
    s_call_arg_count   = 0;
    s_var_snapshot_count = 0;
    close_all_init_cursors();
    s_switch_body      = NULL;
    s_switch_label_count = 0;
    s_enum_count       = 0;
    s_func_body_count  = 0;
    s_func_body_gen++;
    s_object_ir_used   = 0;
    s_object_ir_next   = 0;
    s_object_ir_limit  = 0;
    s_object_batches_loaded = 0;
    g_cf.partial_object_ir = cf_batches_object_ir();
    s_static_literal_count = 0;
    s_cur_core = NULL;
    s_local_count = s_user_lbl_count = s_user_lbl_base = s_user_lbl_highwater = 0;
    s_scope_next = s_scope_current = 0;
    s_scope_count = 0;
    s_parameter_scope = 0;
    s_static_local_seq = 0;
    cf_token_pos              = 0;

    /* The name indexes must be cleared with the tables they describe. */
    sym_index_clear_all();
    cf_decl_reset();
}

/* Template-batch child reset: registries (enums, func bodies, symbol
 * indexes, typedefs, static-local sequence, label counters, object-IR
 * store) are inherited from the template parent by fork and must
 * survive; reset only per-TU transient synth state. */
static void reset_synthesis_batch(void) {
    s_call_arg_count = 0;
    s_var_snapshot_count = 0;
    close_all_init_cursors();
    s_switch_body = NULL;
    s_switch_label_count = 0;
    s_cur_core = NULL;
    s_local_count = 0;
    s_user_lbl_count = 0;
    s_current_scope = 0;
    s_parameter_scope = 0;
    cf_token_pos = g_cf.batch_tok_start;
}

void cf_batch_snapshot_all(void) {
    cf_batch_lex_snapshot();
    g_cf.batch_body_start = s_func_body_count;
}

static uint32_t parse_function_asm_label(void) {
    if (!tok_is_ident_eq(cur_tok(), CF_STR_LIT("__asm__")) &&
        !tok_is_ident_eq(cur_tok(), CF_STR_LIT("__asm")) &&
        !tok_is_ident_eq(cur_tok(), CF_STR_LIT("asm"))) return 0;
    if (!(g_cf.cli_flags & CLI_HOSTED_OBJ))
        cf_die((int)cur_line(), "function assembler labels require native object output");
    cf_token_pos++;
    expect_tok(TOK_LPAREN, "'(' before function assembler label");
    CfStr text = asm_string();
    uint32_t label = (uint32_t)(text.ptr - g_cf.str_pool) + 1;
    if (!text.len || isdigit((unsigned char)text.ptr[0]))
        cf_die((int)cur_line(), "invalid function assembler label");
    for (size_t i = 0; i < text.len; i++) {
        unsigned char c = (unsigned char)text.ptr[i];
        if (!isalnum(c) && c != '_' && c != '.' && c != '$')
            cf_die((int)cur_line(), "invalid function assembler label");
    }
    expect_tok(TOK_RPAREN, "')' after function assembler label");
    return label;
}

/* C99 6.7.5.3: repeated declarations must agree.  An empty parameter list
 * (num_params == 0) is unspecified, so it does not constrain the arity. */
static bool fn_signature_matches(CType old_ret, uint8_t old_np, uint32_t old_off, bool old_va,
                                 CType new_ret, uint8_t new_np, uint32_t new_off, bool new_va) {
    if (!cf_type_compatible(old_ret, new_ret)) return false;
    if (old_va != new_va) return false;
    if (old_np && new_np) {
        if (old_np != new_np) return false;
        for (uint8_t i = 0; i < old_np; i++)
            if (!cf_type_compatible(g_cf.param_types[old_off + i],
                                    g_cf.param_types[new_off + i]))
                return false;
    }
    return true;
}

/* Record a C `alias` attribute declaration for the object writer, which
   * emits it like a file-scope asm `.set` alias (same CfFsAlias table):
   * the alias name becomes a defined symbol at the target's address. */
static void record_decl_alias(CfStr name, DeclAttributes attrs) {
    if (!attrs.alias_target) return;
    if (g_cf.fs_alias_count == g_cf.fs_alias_cap) {
        uint32_t cap = g_cf.fs_alias_cap ? g_cf.fs_alias_cap * 2 : 16;
        CfFsAlias *na = realloc(g_cf.fs_aliases, cap * sizeof(*na));
        if (!na) cf_die((int)cur_line(), "out of memory in alias declaration");
        g_cf.fs_aliases = na;
        g_cf.fs_alias_cap = cap;
    }
    CfFsAlias *al = &g_cf.fs_aliases[g_cf.fs_alias_count++];
    al->name_off = asm_intern_sym(name);
    al->target_off = asm_intern_sym(cf_str_cstr(g_cf.str_pool + attrs.alias_target - 1));
    al->weak = attrs.weak;
}

static void register_function_prototype(CfStr name, FnSig sig, DeclAttributes attrs, uint32_t label) {
    record_decl_alias(name, attrs);
    int eid = cf_synth_find_symbol(SYM_EXTERN, name);
    if (eid < 0) {
        if (g_cf.extern_count >= MAX_EXTERNS) cf_die((int)cur_line(), "too many externs");
        eid = (int)g_cf.extern_count++;
        memset(&g_cf.externs[eid], 0, sizeof(g_cf.externs[eid]));
        sym_index_add(SYM_EXTERN, eid, name);
    }
    ExternFn *ef = &g_cf.externs[eid];
    /* Virtual-header declarations may be redeclared with a user signature;
     * only an object/function kind clash is invalid. */
    if (ef->name[0] && ef->is_var)
        cf_die((int)cur_line(), "redefinition of '%.*s' as a different kind of symbol",
               CF_STR_FMT(name));
    uint8_t visibility = cf_merge_visibility(ef->visibility, attrs.visibility);
    bool no_inline = ef->no_inline || attrs.no_inline;
    bool weak = ef->weak || attrs.weak;
    uint32_t alignment = ef->alignment > attrs.alignment ? ef->alignment : attrs.alignment;
    uint32_t section = ef->section ? ef->section : attrs.section;
    if (ef->section && attrs.section &&
        strcmp(g_cf.str_pool + ef->section - 1, g_cf.str_pool + attrs.section - 1) != 0)
        cf_die((int)cur_line(), "conflicting section attributes for '%.*s'", CF_STR_FMT(name));
    FnNullability nullability = function_nullability(sig, &attrs);
    merge_function_nullability(&nullability, &ef->nullability);
    if (ef->asm_label) {
        if (label && strcmp(g_cf.str_pool + label - 1, g_cf.str_pool + ef->asm_label - 1))
            cf_die((int)cur_line(), "conflicting assembler labels for '%.*s'", CF_STR_FMT(name));
        label = ef->asm_label;
    }
    memset(ef, 0, sizeof(*ef));
    ef->asm_label = label;
    ef->section = section;
    ef->alignment = alignment;
    cf_str_terminate(ef->name, name);
    ef->ret_type = sig.ret_type;
    ef->param_offset = sig.param_offset;
    ef->num_params = sig.num_params;
    ef->is_variadic = sig.is_variadic;
    ef->no_prototype = ef->no_prototype || sig.no_prototype;
    ef->visibility = visibility;
    ef->no_inline = no_inline;
    ef->weak = weak;
    ef->nullability = nullability;
    int cid = cf_synth_find_symbol(SYM_CORE, name);
    if (cid >= 0) {
        g_cf.cores[cid].no_inline |= no_inline;
        g_cf.cores[cid].inline_hint |= attrs.inline_hint;
        g_cf.cores[cid].always_inline |= attrs.always_inline;
        g_cf.cores[cid].is_pure |= attrs.pure;
        if (attrs.interrupt) {
            g_cf.cores[cid].is_interrupt = 1;
            if (attrs.interrupt_kind) g_cf.cores[cid].interrupt_kind = attrs.interrupt_kind;
            g_cf.cores[cid].no_inline = true;
        }
        g_cf.cores[cid].weak |= weak;
        if (alignment > g_cf.cores[cid].alignment) g_cf.cores[cid].alignment = alignment;
        merge_function_nullability(&g_cf.cores[cid].nullability, &nullability);
    }
}

/* ============================================================================
 * Read-only by-value aggregate parameter demotion.
 *
 * C requires a by-value struct parameter to be a distinct object, so the
 * prologue copies the caller's aggregate into the callee's frame.  When the
 * body never writes that copy and never lets its address escape, the copy is
 * unobservable -- but it is not free: pixel_draw() takes the canvas clip Rect
 * by value and is called once per pixel, so the copy (and the field reloads it
 * forces) dominates line_draw.  Aliasing is only safe when nothing in the body
 * can observe the difference either, so this bails on any store outside the
 * copy, any call (which could mutate the caller's object through an alias) and
 * any non-memory use of the private frame slot.  The caller's object is then
 * read directly and the copy stores are dropped.
 * ========================================================================== */
static bool param_base_is(uint16_t w, uint8_t op, int32_t imm) {
    if (w == WIRE_NONE || w >= g_cf.node_count) return false;
    const Node *n = &g_cf.nodes[w];
    return !(n->flags & FLAG_DEAD) && n->op == op && n->imm == imm;
}

static void demote_readonly_struct_param(uint32_t start, uint32_t end,
                                         uint32_t off, uint32_t sz, uint16_t addr_slot) {
    uint16_t src_addr = WIRE_NONE;
    uint32_t copy_stores = 0;

    /* Pass 1: validate that the private slot is only read, and that every
     * write to it is the prologue copy from the incoming address. */
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        uint8_t op = n->op;
        if (op == OP_CORE_CALL || op == OP_CORE_TAIL || op == OP_EXTERN_CALL ||
            op == OP_CALL_IND || op == OP_MEM_BLOCK || op == OP_TLS_ADDR ||
            cf_op_is_atomic(op)) {
            /* A call may write the caller's object through another alias, so the
             * by-value copy would be observable.  Give up. */
            return;
        }
        uint16_t ops[3] = { n->in0, n->in1, n->in2 };
        for (int k = 0; k < 3; k++) {
            uint16_t w = ops[k];
            if (!param_base_is(w, OP_STACK_ADDR, (int32_t)off)) continue;
            if (k != 0 || n->in1 != WIRE_NONE || n->imm < 0 || (uint32_t)n->imm >= sz)
                return;                       /* address escapes / out-of-object use */
            if (op == OP_MEM_LD) continue;      /* plain read of the object */
            if (op != OP_MEM_ST || n->in2 == WIRE_NONE) return;
            const Node *v = &g_cf.nodes[n->in2];
            if (v->op != OP_MEM_LD || v->in1 != WIRE_NONE || v->imm != n->imm ||
                !param_base_is(v->in0, OP_FFLOP_RD, (int32_t)addr_slot))
                return;                       /* write that is not the prologue copy */
            if (src_addr == WIRE_NONE) src_addr = v->in0;
            copy_stores++;
        }
        if (op == OP_MEM_ST || op == OP_POKE8 || op == OP_POKE32 || op == OP_POKE64 ||
            op == OP_VSTORE || op == OP_ATOMIC_ST) {
            /* Any store outside the copy could mutate the caller's object (if the
             * base aliases it) and make the by-value semantics observable. */
            if (op != OP_MEM_ST || !param_base_is(n->in0, OP_STACK_ADDR, (int32_t)off)) return;
        }
    }
    if (src_addr == WIRE_NONE || copy_stores == 0) return;

    /* Pass 2: rewrite reads onto the caller's object and drop the copy. */
    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_MEM_LD && param_base_is(n->in0, OP_STACK_ADDR, (int32_t)off)) {
            n->in0 = src_addr;
        } else if (n->op == OP_MEM_ST && param_base_is(n->in0, OP_STACK_ADDR, (int32_t)off)) {
            n->op = OP_NOP;
            n->in0 = n->in1 = n->in2 = WIRE_NONE;
            n->flags |= FLAG_DEAD;
        }
    }
}

static void fs_asm_emit_body(int core_id);   /* defined with the file-scope asm machinery below */

static void synth_body_range(uint32_t first, uint32_t end, bool compact_object, bool batch_object) {
    for (uint32_t f = first; f < end; f++) {
        FuncBodyInfo *fb = &s_func_bodies[f];
        if (fb->ir_count) continue;
        cf_synth_body_pruned = compact_object && !fb->reachable;
        uint32_t saved_consts = g_cf.const_count;
        uint32_t saved_labels = g_cf.label_count;
        uint32_t saved_strings = g_cf.str_used;
        uint32_t saved_globals = g_cf.global_count;
        uint32_t saved_inits = g_cf.global_init_count;
        if (CF_DEBUG) cf_debug_at(fb->body_tok, g_cf.tokens[fb->body_tok].line);
        s_cur_core_id = fb->core_id;
        s_cur_core    = &g_cf.cores[fb->core_id];
        s_cur_core->start_node      = g_cf.node_count;
        s_cur_core->num_locals      = 0;
        s_cur_core->num_int_flops   = 0;
        s_cur_core->num_fp_flops    = 0;
        s_cur_core->local_mem_bytes = 0;
        s_cur_core->local_mem_cursor = 0;

        if (fb->body_tok == UINT32_MAX) {
            /* File-scope asm text core: emit the encoded bytes verbatim. */
            fs_asm_emit_body(fb->core_id);
            s_cur_core->end_node = g_cf.node_count;
            if (compact_object && !fb->reachable) {
                g_cf.node_count = s_cur_core->start_node;
                g_cf.const_count = saved_consts;
                g_cf.label_count = saved_labels;
                g_cf.str_used = saved_strings;
                s_cur_core->is_defined = 0;
                s_cur_core->state = CF_CORE_PRUNED;
            } else if (batch_object) {
                save_object_ir(fb);
            }
            continue;
        }

        if (g_cf.cli_flags & CLI_VERILOG) {
            uint32_t fn_line = g_cf.tokens[fb->body_tok].line;
            if (cf_hls_pragma_take(fn_line, CF_HLS_PRAGMA_KERNEL, NULL)) {
                s_cur_core->hls_kernel = 1;
            }
            if (cf_hls_pragma_take(fn_line, CF_HLS_PRAGMA_STREAM, NULL)) {
                s_cur_core->hls_stream = 1;
            }
            uint16_t ii_val = 0;
            if (cf_hls_pragma_take(fn_line, CF_HLS_PRAGMA_PIPELINE, &ii_val)) {
                s_cur_core->hls_pipeline_ii = (uint8_t)(ii_val ? ii_val : 1u);
            }
            uint8_t rbits = 64;
            bool runs = false;
            c_type_hls_info(s_cur_core->ret_type, &rbits, &runs);
            s_cur_core->hls_ret_bits = rbits;
            s_cur_core->hls_ret_unsigned = runs ? 1u : 0u;
        }

        s_local_count    = 0;
        s_scope_next     = 0;
        s_scope_current  = 0;
        s_current_scope  = 0;
        s_loop_sp        = 0;
        objc_pool_depth = 0;
        s_if_arm_depth   = 0;
        s_if_body_depth  = 0;
        s_user_lbl_count = s_user_lbl_base = s_user_lbl_highwater = 0;
        var_cache_reset();

        prescan_escaped_locals(fb);

        /* Struct params whose private frame copy is a candidate for demotion. */
        uint32_t demote_off[MAX_CALL_ARGS];
        uint32_t demote_sz[MAX_CALL_ARGS];
        uint16_t demote_slot[MAX_CALL_ARGS];
        uint8_t  demote_n = 0;

        /* Allocate Flip-Flops for parameters (and spill to stack if &param taken) */
        for (uint8_t p = 0; p < s_cur_core->num_params; p++) {
            CType pty = g_cf.param_types[s_cur_core->param_offset + p];
            if ((g_cf.cli_flags & CLI_VERILOG) && p < 16) {
                uint8_t pbits = 64;
                bool puns = false;
                c_type_hls_info(pty, &pbits, &puns);
                s_cur_core->hls_param_bits[p] = pbits;
                s_cur_core->hls_param_unsigned[p] = puns ? 1u : 0u;
            }
            FunctionParam *param = &g_cf.body_params[s_cur_core->body_param_offset + p];
            bool is_fp = ty_is_float(pty);
            uint16_t slot = cf_add_core_slot(s_cur_core, (FlopSlot){
                .is_fp = is_fp, .is_f32 = ty_is_f32(pty),
            });
            if (!ty_is_quad(pty) && !ty_is_wide_int(pty)) cf_flop_count(s_cur_core, is_fp);

            LocalVar *lv = push_local(param->name);
            lv->type        = pty;
            lv->global_idx  = -1;

            if (ty_is_quad(pty) || ty_is_wide_int(pty)) {
                lv->on_stack = 1;
                lv->stack_off = reserve_local_storage(pty, 0);
                param->quad_offset = lv->stack_off;
            } else if (atomic_object(pty) || cf_volatile_qualified(pty) ||
                       is_escaped_name(param->name) || ty_is_struct(pty)) {
                /* Struct params are passed as the address of the caller's object;
                 * give the callee its own memory copy so field access and writes
                 * are safe and identical to pass-by-value semantics. */
                uint32_t al = cf_type_align(pty);
                uint32_t sz = cf_type_size(pty);
                s_cur_core->local_mem_cursor = (s_cur_core->local_mem_cursor + al - 1) & ~(al - 1);
                lv->on_stack  = 1;
                lv->stack_off = s_cur_core->local_mem_cursor;
                s_cur_core->local_mem_cursor += sz;
                if (s_cur_core->local_mem_cursor > s_cur_core->local_mem_bytes)
                    s_cur_core->local_mem_bytes = s_cur_core->local_mem_cursor;
                uint16_t pw = emit_node(OP_FFLOP_RD, FLAG_PURE | type_wire_flags(pty),
                                        0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)slot);
                uint16_t sa = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                        WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lv->stack_off);
                if (ty_is_struct(pty) && !type_is_transparent_union(pty)) {
                    emit_object_copy(sa, pw, sz, volatile_mem_aux(pty), 0);
                    if (!cf_volatile_qualified(pty) && demote_n < MAX_CALL_ARGS) {
                        demote_off[demote_n]  = lv->stack_off;
                        demote_sz[demote_n]   = sz;
                        demote_slot[demote_n] = slot;
                        demote_n++;
                    }
                } else {
                    LVal slv = { LV_MEM, 0, sa, WIRE_NONE, 0, 0, pty };
                    emit_mem_store(slv, pw);
                }
            } else {
                lv->on_stack = 0;
                lv->slot     = slot;
                if (!is_fp && !ty_is_ptr_or_arr(pty) && cf_type_size(pty) < 8) {
                    uint16_t pw = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                            (int32_t)slot);
                    s_var_wire[slot] = normalize_incoming(pw, pty);
                    s_var_dirty[slot] = 1;
                }
            }
        }

        uint32_t saved_type_scope = s_current_scope;
        s_current_scope = fb->param_scope;
        cf_token_pos = fb->body_tok;
        synth_block_in_scope(NULL, true);   /* parameters share the body scope */
        s_current_scope = saved_type_scope;
        flush_dirty_flops();

        if (!g_cf.no_opt) {
            for (uint8_t d = 0; d < demote_n; d++) {
                demote_readonly_struct_param(s_cur_core->start_node, g_cf.node_count,
                                             demote_off[d], demote_sz[d], demote_slot[d]);
            }
        }

        for (uint32_t ul = 0; ul < s_user_lbl_count; ul++) {
            UserLabel *label = &s_user_lbls[ul];
            if (!label->def_node) {
                cf_die(0, "undefined goto label '%.*s' in function '%s'",
                       CF_STR_FMT(label->name), s_cur_core->name);
            }
            g_cf.nodes[label->def_node - 1].aux = label->address_taken;
        }

        /* Ensure implicit return at end of function */
        if (g_cf.node_count == s_cur_core->start_node ||
            g_cf.nodes[g_cf.node_count - 1].op != OP_RET) {
            if (s_cur_core->ret_type.base == TY_VOID && s_cur_core->ret_type.ptr_depth == 0) {
                emit_node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
            } else if (ty_is_quad(s_cur_core->ret_type)) {
                CType type = s_cur_core->ret_type;
                uint16_t zero = quad_result_slot(type);
                emit_zero_stack_bytes((uint32_t)g_cf.nodes[zero].imm, 16);
                emit_node(OP_RET, 0, ARG_QUAD, zero, WIRE_NONE, WIRE_NONE, 0);
            } else if (ty_is_wide_int(s_cur_core->ret_type)) {
                uint16_t zero = wide_from_const(0);
                emit_node(OP_RET, 0, 0, zero, WIRE_NONE, WIRE_NONE, (int32_t)cf_wide_bytes());
            } else if (ty_is_struct(s_cur_core->ret_type) && s_cur_core->sret_r10) {
                /* Falling off a struct-returning function: return a zeroed
                 * record through the r10 caller buffer. */
                CType type = s_cur_core->ret_type;
                uint16_t zero = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                          (int32_t)reserve_local_storage(type, 0));
                emit_zero_stack_bytes((uint32_t)g_cf.nodes[zero].imm, cf_type_size(type));
                emit_node(OP_RET, 0, 0, zero, WIRE_NONE, WIRE_NONE, 0);
            } else {
                uint16_t z = ty_is_f32(s_cur_core->ret_type) ? emit_const_f32(0.0f)
                           : (ty_is_float(s_cur_core->ret_type) ? emit_const_f64(0) : emit_const_int(0));
                emit_node(OP_RET, type_wire_flags(s_cur_core->ret_type), 0, z, WIRE_NONE, WIRE_NONE, 0);
            }
        }

        /* 16-byte align local_mem_bytes */
        s_cur_core->local_mem_bytes = (s_cur_core->local_mem_bytes + 15u) & ~15u;
        s_cur_core->end_node = g_cf.node_count;
        if (compact_object && !fb->reachable) {
            /* Keep validation of unused definitions without retaining their IR.
             * Block-scope statics registered while validating this body must
             * not leak into the output either (their pointer initializers
             * would become stray .data relocations in pruned TUs). */
            g_cf.node_count = s_cur_core->start_node;
            g_cf.const_count = saved_consts;
            g_cf.label_count = saved_labels;
            g_cf.str_used = saved_strings;
            g_cf.global_init_count = saved_inits;
            for (uint32_t gi = saved_globals; gi < g_cf.global_count; gi++) {
                /* replacement = target+1, so 1 would alias global 0 (and
                 * self-loop when gi==0).  Target the slot itself instead:
                 * every writer skips replaced globals, and the bounded
                 * cf_global_definition walk stops on the self-link.  Also
                 * hide the slot from symbol lookup so no later lookup can
                 * resolve to this dead definition. */
                g_cf.globals[gi].replacement = (uint16_t)(gi + 1);
                SymIndex *ix = &s_symbols[SYM_GLOBAL];
                if (gi < ix->capacity) ix->entries[gi].name.len = 0;
            }
            s_cur_core->is_defined = 0;
            s_cur_core->state = CF_CORE_PRUNED;
        } else if (batch_object) {
            save_object_ir(fb);
        }
    }
}

#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
static enum ObjectBodyKind object_body_kind(const FuncBodyInfo *body) {
    enum ObjectBodyKind result = OBJECT_BODY_WORKER;
    for (uint32_t i = body->body_tok; i < body->body_end; i++) {
        uint16_t kind = g_cf.tokens[i].kind;
        if (kind == TOK_IDENT && g_cf.tokens[i].len >= 5 &&
            !memcmp(tok_name(&g_cf.tokens[i]).ptr, "__sl_", 5)) return OBJECT_BODY_UNSAFE;
        if (kind == TOK_KW_STATIC) result = OBJECT_BODY_STATIC;
        if (kind == TOK_KW_EXTERN || kind == TOK_KW_TYPEDEF) return OBJECT_BODY_BARRIER;
        if (kind != TOK_KW_STRUCT && kind != TOK_KW_UNION && kind != TOK_KW_ENUM) continue;

        /* Bare references to a record known at the start of the region do
         * not change type lookup. Parse all definitions in source order. */
        const Token *tag = &g_cf.tokens[i + 1];
        const Token *after = tag + 1;
        if (tag->kind != TOK_IDENT || is_attribute(tag) || is_attribute(after) ||
            after->kind == TOK_LBRACE ||
            (kind != TOK_KW_ENUM && cf_synth_find_symbol(SYM_STRUCT, tok_name(tag)) < 0))
            return OBJECT_BODY_BARRIER;
    }
    return result;
}

bool cf_synth_object_body_span(uint32_t first, uint32_t end) {
    uint32_t externs = g_cf.extern_count, globals = g_cf.global_count;
    uint32_t records = g_cf.struct_count, enums = s_enum_count;
    s_check_span_declarations = true;
    for (uint32_t i = first; i < end; i++) {
        FuncBodyInfo *body = &s_func_bodies[i];
        body->ir_count = 0;
        if (body->object_kind == OBJECT_BODY_WORKER)
            synth_body_range(i, i + 1, true, true);
    }
    s_object_ir_next = first;
    s_object_ir_limit = end;
    return !s_object_span_mutates_decls && externs == g_cf.extern_count &&
           globals == g_cf.global_count && records == g_cf.struct_count &&
           enums == s_enum_count && !cf_decl_warned_about_attributes();
}

typedef struct {
    uint32_t first, end, tokens;
} ObjectSourceSpan;

static int compare_source_spans(const void *ap, const void *bp) {
    const ObjectSourceSpan *a = ap, *b = bp;
    if (a->tokens != b->tokens) return a->tokens > b->tokens ? -1 : 1;
    return (a->first > b->first) - (a->first < b->first);
}

static void dispatch_source_spans(ObjectSourceSpan *spans, unsigned count) {
    /* Dispatch the longest work first to shorten the tail of the batch. */
    qsort(spans, count, sizeof(*spans), compare_source_spans);
    for (unsigned i = 0; i < count; i++)
        cf_arm64_object_source_span(spans[i].first, spans[i].end, false);
}

static CF_NOINLINE bool synth_object_source_spans(void) {
    unsigned jobs = cf_arm64_object_source_jobs();
    if (!jobs || cf_decl_warned_about_attributes()) return false;
    for (uint32_t i = 0; i < g_cf.global_count; i++)
        if (!g_cf.globals[i].byte_size) return false;
    uint32_t worker_tokens = 0;
    unsigned barriers = 0;
    for (uint32_t i = 0; i < s_func_body_count; i++) {
        FuncBodyInfo *body = &s_func_bodies[i];
        enum ObjectBodyKind kind = object_body_kind(body);
        if (kind == OBJECT_BODY_UNSAFE) return false;
        body->object_kind = kind;
        if (kind == OBJECT_BODY_BARRIER) barriers++;
        if (kind == OBJECT_BODY_WORKER) {
            worker_tokens += body->body_end - body->body_tok;
        } else {
            /* Leave diagnostics from serial declarations in source order. */
            for (uint32_t j = body->body_tok; j < body->body_end; j++)
                if (is_attribute(&g_cf.tokens[j])) return false;
        }
    }
    if (barriers > 8 || worker_tokens < 50000) return false;
    uint32_t target = worker_tokens / jobs;
    uint32_t start = 0, pending = 0;
    ObjectSourceSpan spans[MAX_CORES];
    unsigned span_count = 0;
    bool have_parent_ir = false;
    /* Each region ends before a declaration that can affect later syntax. */
    cf_arm64_object_source_begin();
    for (uint32_t i = 0; i < s_func_body_count; i++) {
        FuncBodyInfo *body = &s_func_bodies[i];
        if (body->object_kind == OBJECT_BODY_WORKER) {
            uint32_t tokens = body->body_end - body->body_tok;
            if (pending && pending + tokens > target && (pending >= target / 2 || tokens >= target)) {
                spans[span_count++] = (ObjectSourceSpan){start, i, pending};
                start = i;
                pending = 0;
            }
            pending += tokens;
        } else {
            if (body->object_kind == OBJECT_BODY_BARRIER) {
                if (pending) spans[span_count++] = (ObjectSourceSpan){start, i, pending};
                dispatch_source_spans(spans, span_count);
                span_count = 0;
                start = i + 1;
                pending = 0;
            }
            uint32_t globals = g_cf.global_count;
            /* A body with a static local can also declare a function with
             * block scope. Preserve source order for that declaration. */
            s_check_span_declarations = body->object_kind == OBJECT_BODY_STATIC;
            s_object_span_mutates_decls = false;
            synth_body_range(i, i + 1, true, true);
            s_check_span_declarations = false;
            if (s_object_span_mutates_decls) {
                s_object_span_mutates_decls = false;
                cf_arm64_object_source_cancel();
                return true;
            }
            for (uint32_t g = globals; g < g_cf.global_count; g++) {
                if (!g_cf.globals[g].byte_size) {
                    cf_arm64_object_source_cancel();
                    return true;
                }
            }
            have_parent_ir |= body->ir_count != 0;
        }
    }
    if (pending) spans[span_count++] = (ObjectSourceSpan){start, s_func_body_count, pending};
    dispatch_source_spans(spans, span_count);
    if (have_parent_ir) cf_arm64_object_source_span(0, s_func_body_count, true);
    for (uint32_t i = 0; i < s_func_body_count; i++) {
        const FuncBodyInfo *body = &s_func_bodies[i];
        if (!body->reachable) {
            g_cf.cores[body->core_id].is_defined = 0;
            g_cf.cores[body->core_id].state = CF_CORE_PRUNED;
        }
    }
    return true;
}
#endif

/* ============================================================================
 * Runtime capability registration (src/ir/rt_caps.h)
 *
 * A program calls `cfrt_*` without a declaration. After Pass A has collected the
 * program's own symbols, every such name in the token stream becomes a *defined*
 * core: the catalog supplies the signature, `cf_rt_cap_emit()` writes the body
 * as netlist nodes, and the call site is an ordinary OP_CORE_CALL. The optimizer,
 * the register allocator and every backend therefore treat the synthesized
 * runtime exactly like hand-written code -- and the same body reaches ARM64, x64,
 * WebAssembly, the JVM target and the Verilog FSMD emitter with no per-target
 * work and no runtime library to link.
 *
 * Ids are assigned after Pass A so the program's own cores keep their ids and
 * `main` stays where the pipeline expects it.
 * ============================================================================ */
static void define_runtime_capability(CfRtCap cap, CfStr name) {
    if (cf_synth_find_symbol(SYM_CORE, name) >= 0) return;   /* the program won */
    if (cf_synth_find_symbol(SYM_GLOBAL, name) >= 0) return;
    if (g_cf.core_count >= MAX_CORES)
        cf_die(0, "too many functions for a runtime capability");

    CType ret_type;
    CType params[CF_RT_MAX_PARAMS];
    uint8_t nparams = 0;
    if (!cf_rt_cap_signature(cap, &ret_type, params, &nparams))
        cf_die(0, "runtime capability '%s' has no signature", cf_rt_cap_name(cap));

    /* CORE has no body here. Its C source is compiled as its own translation
     * unit by cf_rt_core_prepare() and bound by address before this program is
     * compiled, so the frontend only needs the signature: the call is an
     * ordinary call to a symbol that already exists. */
    if (cf_rt_cap_kind(cap) == CF_RT_KIND_LOWERED) {
        /* The body was appended to this translation unit before it was parsed,
         * so Pass A must already have defined it. */
        cf_die(0, "internal: lowered capability '%s' has no body in this unit",
               cf_rt_cap_name(cap));
    }
    if (cf_rt_cap_kind(cap) == CF_RT_KIND_CORE) {
        FnSig sig = {
            .ret_type     = ret_type,
            .param_offset = cf_reserve_param_types(nparams),
            .num_params   = nparams,
            .is_variadic  = 0,
        };
        if (nparams)
            memcpy(g_cf.param_types + sig.param_offset, params, nparams * sizeof(CType));
        DeclAttributes attrs;
        memset(&attrs, 0, sizeof attrs);
        register_function_prototype(name, sig, attrs, 0);
        return;
    }

    int cid = (int)g_cf.core_count++;
    IPCore *c = &g_cf.cores[cid];
    cf_reset_core(c);
    cf_str_terminate(c->name, name);
    sym_index_add(SYM_CORE, cid, name);

    c->ret_type     = ret_type;
    c->num_params   = nparams;
    c->param_offset = cf_reserve_param_types(nparams);
    if (nparams) memcpy(g_cf.param_types + c->param_offset, params, nparams * sizeof(CType));

    static const char *const arg_names[CF_RT_MAX_PARAMS] = { "a0", "a1", "a2", "a3", "a4" };
    CfStr names[CF_RT_MAX_PARAMS];
    for (uint8_t p = 0; p < nparams; p++) names[p] = cf_str_cstr(arg_names[p]);
    c->body_param_offset = cf_save_body_params(names, nparams);

    c->is_defined = 1;
    c->state      = CF_CORE_SYNTHESIZED;
    /* Internal linkage: every translation unit that calls a capability carries
     * its own copy, so a multi-TU link never sees two definitions of it. */
    c->is_static  = 1;
    /* A port capability must survive as a call: the Verilog emitter turns the
     * call into handshake port drives, which inlining would erase. */
    c->no_inline  = cf_rt_cap_kind(cap) == CF_RT_KIND_PORT ||
                    cf_rt_cap_keep_call(cap);
    if (g_cf.cli_flags & CLI_VERILOG) {
        uint8_t bits = 64;
        bool uns = false;
        c_type_hls_info(ret_type, &bits, &uns);
        c->hls_ret_bits     = bits;
        c->hls_ret_unsigned = uns ? 1u : 0u;
    }
    for (uint8_t p = 0; p < nparams; p++) {
        if ((g_cf.cli_flags & CLI_VERILOG) && p < 16) {
            uint8_t bits = 64;
            bool uns = false;
            c_type_hls_info(params[p], &bits, &uns);
            c->hls_param_bits[p]     = bits;
            c->hls_param_unsigned[p] = uns ? 1u : 0u;
        }
        bool fp = params[p].base == TY_F32 || params[p].base == TY_F64;
        cf_add_core_slot(c, (FlopSlot){ .is_fp = fp, .is_f32 = params[p].base == TY_F32 });
        cf_flop_count(c, params[p].base == TY_F64);
    }

    c->start_node = g_cf.node_count;
    cf_rt_cap_emit(c, cap);
    c->end_node = g_cf.node_count;
    if (cf_batches_object_ir()) save_synthetic_body(cid);
}

static void define_runtime_capabilities(void) {
    bool seen[CF_RT_CAP_COUNT];
    memset(seen, 0, sizeof seen);
    for (uint32_t i = 0; i < g_cf.tok_count; i++) {
        const Token *t = &g_cf.tokens[i];
        if (t->kind != TOK_IDENT || t->len < 5) continue;
        const char *text = g_cf.pp_buf + t->val;
        if (memcmp(text, "cfrt_", 5) != 0) continue;
        CfStr name = cf_str(text, t->len);
        CfRtCap cap = cf_rt_cap_lookup(name);
        if (cap == CF_RT_CAP_NONE)
            cf_die((int)t->line, "unknown runtime capability '%.*s' (see --rt-list)",
                   CF_STR_FMT(name));
        /* A CORE capability is compiled C, so it needs machine code and a link
         * step. Say so at the call site instead of letting the symbol go
         * unresolved in the backend. */
        if (cf_rt_cap_kind(cap) == CF_RT_KIND_CORE && !cf_rt_core_available())
            cf_die((int)t->line,
                   "runtime capability '%.*s' is CORE: it is compiled C with no netlist body, "
                   "so it needs a native link step (JIT, --exe or --link); not -c or --verilog",
                   CF_STR_FMT(name));
        if ((unsigned)cap >= CF_RT_CAP_COUNT) continue;
        if (seen[(unsigned)cap]) continue;
        seen[(unsigned)cap] = true;
        define_runtime_capability(cap, name);
    }
}

static bool cf_init_is_tls(uint32_t offset) {
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        const GlobalVar *var = &g_cf.globals[i];
        if (var->thread_local && offset >= var->data_off &&
            offset - var->data_off < var->byte_size)
            return true;
    }
    return false;
}

static void declare_global_object(CType ty, CfStr name, DeclAttributes attrs,
                                  bool is_ext, bool is_stat) {
    /* `extern int x;` with no initializer declares an object that lives in
     * another translation unit (or libc, e.g. stdout/stderr).  Do not reserve
     * arena space for it: register it as an extern and load the real object
     * through dlsym at each use site. */
    if (is_ext && peek_kind() != TOK_ASSIGN) {
        /* `extern typeof(f) f;` redeclares a function, not an object. */
        if (ty.fn_sig && !ty.ptr_depth && !ty.is_array) {
            register_function_prototype(name, g_cf.fn_sigs[ty.fn_sig - 1], attrs, 0);
            return;
        }
        register_extern_var(name, ty, attrs);
        return;
    }
    /* A file-scope `register T x asm("reg");` declaration binds x to a
     * register and declares no storage (current_stack_pointer in asm.h):
     * treat it as an extern declaration, never a tentative definition. */
    if (attrs.asm_reg && peek_kind() != TOK_ASSIGN) {
        register_extern_var(name, ty, attrs);
        return;
    }
    /* An alias declaration defines no storage: the name denotes the target
     * object (emitted by the writer from the alias table); references
     * resolve through an extern registration of the same name. */
    if (attrs.alias_target) {
        record_decl_alias(name, attrs);
        register_extern_var(name, ty, attrs);
        return;
    }
    if (g_cf.global_count >= MAX_GLOBALS) cf_die((int)cur_line(), "too many global variables");

    uint32_t gi = g_cf.global_count++;
    GlobalVar *gv = &g_cf.globals[gi];
    memset(gv, 0, sizeof(*gv));
    /* Repeated file-scope declarations are tentative definitions or
     * redefinitions.  Resolve them through the symbol table in every output
     * mode, not only the native-object writer. */
    int prior = cf_synth_find_symbol(SYM_GLOBAL, name);
    int decl = cf_synth_find_symbol(SYM_EXTERN, name);
    if (decl >= 0 && !g_cf.externs[decl].is_var)
        cf_die((int)cur_line(), "redefinition of '%.*s' as a different kind of symbol",
               CF_STR_FMT(name));
    /* An `extern` declaration before the first definition has external
     * linkage; a later `static` definition of the same object would change it.
     * `static int g; extern int g;` stays legal. */
    if (decl >= 0 && is_stat && prior < 0 && g_cf.externs[decl].is_var)
        cf_die((int)cur_line(), "static declaration of '%.*s' follows non-static declaration",
               CF_STR_FMT(name));
    if ((decl >= 0 && g_cf.externs[decl].thread_local != attrs.thread_local) ||
        (prior >= 0 && g_cf.globals[prior].thread_local != attrs.thread_local))
        cf_die((int)cur_line(), "conflicting thread storage for '%.*s'", CF_STR_FMT(name));
    gv->thread_local = attrs.thread_local;
    gv->weak = attrs.weak || (decl >= 0 && g_cf.externs[decl].weak) ||
               (prior >= 0 && g_cf.globals[prior].weak);
    if (is_stat && gv->weak)
        cf_die((int)cur_line(), "weak object requires external linkage");
    gv->visibility = cf_merge_visibility(decl >= 0 ? g_cf.externs[decl].visibility : 0,
                                       attrs.visibility);
    if (prior >= 0)
        gv->visibility = cf_merge_visibility(g_cf.globals[prior].visibility, gv->visibility);
    gv->section = attrs.section;
    if (!gv->section && decl >= 0 && g_cf.externs[decl].is_var)
        gv->section = g_cf.externs[decl].section;
    if (prior >= 0 && g_cf.globals[prior].section) {
        if (!gv->section)
            gv->section = g_cf.globals[prior].section;
        else if (strcmp(g_cf.str_pool + gv->section - 1,
                        g_cf.str_pool + g_cf.globals[prior].section - 1) != 0)
            cf_die((int)cur_line(), "conflicting section attributes for '%.*s'", CF_STR_FMT(name));
    }
    gv->asm_reg = attrs.asm_reg;
    if (!gv->asm_reg && decl >= 0 && g_cf.externs[decl].is_var)
        gv->asm_reg = g_cf.externs[decl].asm_reg;
    if (prior >= 0 && g_cf.globals[prior].asm_reg) {
        if (!gv->asm_reg)
            gv->asm_reg = g_cf.globals[prior].asm_reg;
        else if (gv->asm_reg != g_cf.globals[prior].asm_reg)
            cf_die((int)cur_line(), "conflicting register asm labels for '%.*s'", CF_STR_FMT(name));
    }
    cf_str_terminate(gv->name, name);
    sym_index_add(SYM_GLOBAL, gi, name);
    gv->is_static = is_stat ? 1 : 0;
    gv->has_init = peek_kind() == TOK_ASSIGN;
    if (prior >= 0 && g_cf.globals[prior].is_static != gv->is_static)
        cf_die((int)cur_line(), "%s declaration of '%s' follows %s declaration",
               gv->is_static ? "static" : "non-static", gv->name,
               gv->is_static ? "non-static" : "static");

    /* Parse optional initializer first if unsized array `int a[] = {1,2,3};` */
    uint32_t al = object_alignment(ty, attrs.alignment);
    if (prior >= 0 && g_cf.globals[prior].alignment > al)
        al = g_cf.globals[prior].alignment;
    gv->alignment = (uint16_t)al;
    g_cf.data_used = (g_cf.data_used + al - 1) & ~(al - 1);
    gv->data_off = g_cf.data_used;

    /* Publish the type before the initializer: an initializer may refer to the
     * object being defined (`&S_sfx[i]` inside S_sfx[]). */
    gv->type = ty;
    CType storage_type = ty;
    /* A tentative definition of an incomplete array has one element at the end
     * of the translation unit; keep the declared type incomplete so a later
     * complete declaration stays compatible. */
    if (!gv->has_init && storage_type.is_array && !storage_type.array_len)
        storage_type.array_len = 1;
    if (gv->has_init) {
        cf_token_pos++;
        gv->byte_size = parse_glob_init_into(gv->data_off, &ty, true);
    } else {
        gv->byte_size = cf_type_size(storage_type);
    }
    gv->type = ty;
    /* An initializer may complete a previously incomplete array type, so
     * compare the finalized type with every earlier declaration. */
    if (prior >= 0 && !cf_type_compatible(g_cf.globals[prior].type, ty))
        cf_die((int)cur_line(), "redefinition of '%s' with a different type", gv->name);
    if (decl >= 0 && !cf_type_compatible(g_cf.externs[decl].ret_type, ty))
        cf_die((int)cur_line(), "conflicting types for '%s'", gv->name);
    if ((gv->byte_size ? gv->byte_size : 1) > DATA_ARENA_SIZE - g_cf.data_used)
        cf_die((int)cur_line(), "global data arena overflow");
    /* Every global gets a unique arena offset, even zero-size ones:
     * object writers resolve references by offset, and sharing an
     * offset with a custom-section neighbour misattributes the
     * reference to that neighbour's section. */
    g_cf.data_used += gv->byte_size ? gv->byte_size : 1;

    if (prior >= 0) {
        GlobalVar *prev = &g_cf.globals[prior];
        if (prev->has_init && gv->has_init)
            cf_die((int)cur_line(), "multiple definitions of '%s'", gv->name);
        if (gv->has_init || (!prev->has_init && gv->byte_size > prev->byte_size))
            prev->replacement = (uint16_t)(gi + 1);
        else {
            gv->replacement = (uint16_t)(prior + 1);
            prev->alignment = gv->alignment;
            prev->visibility = gv->visibility;
            prev->weak = gv->weak;
        }
    }
}

/* ---- File-scope asm -------------------------------------------------------
 * Bare asm() at file scope in the kernel defines whole objects: a .text
 * stub (`__static_call_return: ret`) or a .rodata template blob
 * (fineibt_preamble_start/end).  Statements are encoded with the inline-asm
 * operand parser/encoder into one byte group per contiguous section run.
 * Local label fixups are patched in place; external references in data
 * groups become ordinary global-initializer relocations.  Text groups are
 * materialized as synthetic cores in Pass B (sentinel FuncBodyInfo).  A
 * group whose section is a __ksymtab section keeps the historical skip:
 * the C-level EXPORT_SYMBOL entries already carry that information. */

typedef struct {
    CfStr name;
    uint32_t off;
} FsAsmLabel;

typedef struct {
    CfStr sym;           /* named symbol (empty for numeric refs) */
    uint32_t field_off;
    int32_t add;
    uint32_t width;    /* field width in bytes: 4 or 8 */
    bool pc_rel;
    int32_t num;         /* numeric label number, or -1 for named */
    int32_t dir;         /* numeric: -1 = backward (b), +1 = forward (f) */
    uint32_t seq;        /* numeric occurrences recorded before this ref */
} FsAsmFixup;

typedef struct {
    int32_t num;         /* numeric label number, or -1 for a named symbol */
    uint32_t off;
} FsNumLabel;

typedef struct {
    CfStr section;
    uint8_t *bytes;
    uint32_t len, cap;
    FsAsmLabel labels[64];
    uint32_t nlabels;
    FsNumLabel numlabels[64];
    uint32_t nnumlabels;
    FsAsmFixup fixups[64];
    uint32_t nfixups;
    bool any_code;       /* an instruction or data directive was encoded */
    bool ksymtab;        /* __ksymtab or .discard.* section: never materialized */
    char **sym_allocs;   /* stable name copies, freed at flush */
    uint32_t nsym_allocs, sym_alloc_cap;
} FsAsmGroup;

/* Copy a name slice into stable storage owned by the group.  Pool slices
 * dangle when the string pool reallocates, so every name that outlives a
 * single statement must go through here. */
static CfStr fs_stable_sym(FsAsmGroup *g, CfStr s) {
    char *copy = malloc(s.len + 1);
    if (!copy) cf_die((int)cur_line(), "out of memory in file-scope asm");
    memcpy(copy, s.ptr, s.len);
    copy[s.len] = 0;
    if (g->nsym_allocs == g->sym_alloc_cap) {
        uint32_t cap = g->sym_alloc_cap ? g->sym_alloc_cap * 2 : 16;
        g->sym_allocs = realloc(g->sym_allocs, cap * sizeof(*g->sym_allocs));
        if (!g->sym_allocs) cf_die((int)cur_line(), "out of memory in file-scope asm");
        g->sym_alloc_cap = cap;
    }
    g->sym_allocs[g->nsym_allocs++] = copy;
    return cf_str(copy, s.len);
}

typedef struct {
    CfStr name;
    uint8_t *bytes;
    uint32_t len;
    bool is_global;
    bool is_weak;
    int32_t core_id;   /* registered in Pass A; nodes emitted in Pass B */
    int32_t chunk_idx; /* >=0: relocatable asmsec chunk instead of fixed bytes */
} FsTextFunc;

static FsTextFunc *s_fs_texts;
static uint32_t s_fs_text_count, s_fs_text_cap;
static uint32_t s_fs_anon_seq;

/* Unique internal name for anonymous file-scope asm data objects. */
static CfStr fs_anon_name(void) {
    char buf[32];
    snprintf(buf, sizeof(buf), ".fs_asm_anon%u", s_fs_anon_seq++);
    return cf_str(g_cf.str_pool + asm_intern_sym(cf_str_cstr(buf)), strlen(buf));
}

static void fs_asm_put(FsAsmGroup *g, const uint8_t *bytes, uint32_t n) {
    if (g->len + n > g->cap) {
        uint32_t cap = g->cap ? g->cap * 2 : 64;
        while (cap < g->len + n) cap *= 2;
        g->bytes = realloc(g->bytes, cap);
        if (!g->bytes) cf_die((int)cur_line(), "out of memory in file-scope asm");
        g->cap = cap;
    }
    memcpy(g->bytes + g->len, bytes, n);
    g->len += n;
}

static void fs_asm_pad(FsAsmGroup *g, uint32_t n, uint8_t fill) {
    uint8_t zeros[32] = {0};
    memset(zeros, fill, sizeof(zeros));
    while (n) {
        uint32_t take = n > sizeof(zeros) ? sizeof(zeros) : n;
        fs_asm_put(g, zeros, take);
        n -= take;
    }
}

static const FsAsmLabel *fs_asm_find_label(const FsAsmGroup *g, CfStr name) {
    for (uint32_t i = 0; i < g->nlabels; i++)
        if (cf_str_eq(g->labels[i].name, name)) return &g->labels[i];
    return NULL;
}

/* Resolve a numeric-label fixup to a group offset, or -1. */
static int64_t fs_asm_resolve_num(const FsAsmGroup *g, const FsAsmFixup *fx) {
    if (fx->dir < 0) {
        for (uint32_t i = fx->seq; i > 0; i--) {
            const FsNumLabel *nl = &g->numlabels[i - 1];
            if (nl->num == fx->num) return (int64_t)nl->off;
        }
    } else {
        for (uint32_t i = fx->seq; i < g->nnumlabels; i++) {
            const FsNumLabel *nl = &g->numlabels[i];
            if (nl->num == fx->num) return (int64_t)nl->off;
        }
    }
    return -1;
}

static bool fs_asm_fixup_internal_pc(const FsAsmGroup *g, const FsAsmFixup *fx) {
    if (!fx->pc_rel) return false;
    if (fx->num >= 0) return fs_asm_resolve_num(g, fx) >= 0;
    return fs_asm_find_label(g, fx->sym) != NULL;
}

static bool fs_asm_name_listed(const CfStr *list, uint32_t n, CfStr name) {
    for (uint32_t i = 0; i < n; i++)
        if (cf_str_eq(list[i], name)) return true;
    return false;
}

/* Small constant evaluator for file-scope asm directive operands
 * (numbers, character constants, unary -, binary arithmetic/shifts,
 * parentheses).  Advances *text past the expression. */
typedef struct {
    const char *p, *end;
} FsConstCur;

static void fs_const_space(FsConstCur *c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t')) c->p++;
}

static int64_t fs_const_expr(FsConstCur *c);

static int64_t fs_const_atom(FsConstCur *c) {
    fs_const_space(c);
    if (c->p >= c->end) cf_die((int)cur_line(), "expected constant in file-scope asm directive");
    if (*c->p == '(') {
        c->p++;
        int64_t v = fs_const_expr(c);
        fs_const_space(c);
        if (c->p >= c->end || *c->p != ')')
            cf_die((int)cur_line(), "expected ')' in file-scope asm constant");
        c->p++;
        return v;
    }
    if (*c->p == '\'') {
        c->p++;
        if (c->p >= c->end) cf_die((int)cur_line(), "unterminated character constant in file-scope asm");
        int64_t v;
        if (*c->p == '\\' && c->p + 1 < c->end) {
            c->p++;
            switch (*c->p) {
                case 'n': v = '\n'; break;
                case 't': v = '\t'; break;
                case 'r': v = '\r'; break;
                case '0': v = 0; break;
                default: v = (unsigned char)*c->p; break;
            }
            c->p++;
        } else {
            v = (unsigned char)*c->p++;
        }
        if (c->p >= c->end || *c->p != '\'')
            cf_die((int)cur_line(), "unterminated character constant in file-scope asm");
        c->p++;
        return v;
    }
    if (*c->p == '-') { c->p++; return -fs_const_atom(c); }
    if (*c->p == '+') { c->p++; return fs_const_atom(c); }
    if (*c->p == '~') { c->p++; return ~fs_const_atom(c); }
    if (!isdigit((unsigned char)*c->p))
        cf_die((int)cur_line(), "non-constant operand '%.*s' in file-scope asm directive",
               (int)(c->end - c->p > 40 ? 40 : c->end - c->p), c->p);
    uint64_t v = 0;
    if (c->p + 1 < c->end && c->p[0] == '0' && (c->p[1] == 'x' || c->p[1] == 'X')) {
        c->p += 2;
        while (c->p < c->end && isxdigit((unsigned char)*c->p)) {
            char ch = *c->p++;
            v = v * 16 + (uint64_t)(ch >= 'a' ? ch - 'a' + 10 : ch >= 'A' ? ch - 'A' + 10 : ch - '0');
        }
    } else if (*c->p == '0' && c->p + 1 < c->end && isdigit((unsigned char)c->p[1])) {
        while (c->p < c->end && *c->p >= '0' && *c->p <= '7') v = v * 8 + (uint64_t)(*c->p++ - '0');
    } else {
        while (c->p < c->end && isdigit((unsigned char)*c->p)) v = v * 10 + (uint64_t)(*c->p++ - '0');
    }
    while (c->p < c->end && (*c->p == 'u' || *c->p == 'U' || *c->p == 'l' || *c->p == 'L')) c->p++;
    return (int64_t)v;
}

static int64_t fs_const_mul(FsConstCur *c) {
    int64_t v = fs_const_atom(c);
    for (;;) {
        fs_const_space(c);
        if (c->p < c->end && *c->p == '*') { c->p++; v *= fs_const_atom(c); }
        else if (c->p < c->end && *c->p == '/') { c->p++; int64_t d = fs_const_atom(c); if (!d) cf_die((int)cur_line(), "division by zero in file-scope asm constant"); v /= d; }
        else if (c->p < c->end && *c->p == '%') { c->p++; int64_t d = fs_const_atom(c); if (!d) cf_die((int)cur_line(), "division by zero in file-scope asm constant"); v %= d; }
        else return v;
    }
}

static int64_t fs_const_add(FsConstCur *c) {
    int64_t v = fs_const_mul(c);
    for (;;) {
        fs_const_space(c);
        if (c->p < c->end && *c->p == '+') { c->p++; v += fs_const_mul(c); }
        else if (c->p < c->end && *c->p == '-') { c->p++; v -= fs_const_mul(c); }
        else return v;
    }
}

static int64_t fs_const_shift(FsConstCur *c) {
    int64_t v = fs_const_add(c);
    for (;;) {
        fs_const_space(c);
        if (c->p + 1 < c->end && c->p[0] == '<' && c->p[1] == '<') { c->p += 2; v <<= fs_const_add(c); }
        else if (c->p + 1 < c->end && c->p[0] == '>' && c->p[1] == '>') { c->p += 2; v >>= fs_const_add(c); }
        else return v;
    }
}

static int64_t fs_const_expr(FsConstCur *c) {
    int64_t v = fs_const_shift(c);
    for (;;) {
        fs_const_space(c);
        if (c->p < c->end && *c->p == '|') { c->p++; v |= fs_const_shift(c); }
        else if (c->p < c->end && *c->p == '^') { c->p++; v ^= fs_const_shift(c); }
        else if (c->p < c->end && *c->p == '&') { c->p++; v &= fs_const_shift(c); }
        else return v;
    }
}

static int64_t fs_asm_const(CfStr *text) {
    FsConstCur c = {text->ptr, text->ptr + text->len};
    int64_t v = fs_const_expr(&c);
    fs_const_space(&c);
    text->ptr = c.p;
    text->len = (size_t)(c.end - c.p);
    return v;
}

/* True when `off` lies inside a fixup field that will be recorded as a
 * relocation (everything except internal PC-relative fields, which are
 * patched into the bytes before recording). */
static bool fs_asm_reloc_field_at(const FsAsmGroup *g, uint32_t off) {
    for (uint32_t i = 0; i < g->nfixups; i++) {
        const FsAsmFixup *fx = &g->fixups[i];
        if (fs_asm_fixup_internal_pc(g, fx)) continue;
        if (off >= fx->field_off && off < fx->field_off + fx->width) return true;
    }
    return false;
}

static bool fs_str_contains(CfStr hay, const char *needle) {
    size_t nl = strlen(needle);
    if (nl > hay.len) return false;
    for (size_t i = 0; i + nl <= hay.len; i++)
        if (!memcmp(hay.ptr + i, needle, nl)) return true;
    return false;
}

static void fs_asm_store32(uint8_t *bytes, uint32_t off, uint32_t v) {
    bytes[off] = (uint8_t)v;
    bytes[off + 1] = (uint8_t)(v >> 8);
    bytes[off + 2] = (uint8_t)(v >> 16);
    bytes[off + 3] = (uint8_t)(v >> 24);
}

/* Materialize one encoded group.  Returns true when bytes were made live. */
static bool fs_asm_flush_group(FsAsmGroup *g, const CfStr *globals, uint32_t ng,
                               const CfStr *weaks, uint32_t nw) {
    bool materialized = false;
    if (!g->ksymtab && g->any_code && g->len) {
        materialized = true;
        bool is_text = fs_str_contains(g->section, ".text");   /* .text, .entry.text, .init.text, ... */
        if (!g->nlabels && is_text)
            cf_die((int)cur_line(), "file-scope asm section '%.*s' has code but no label",
                   CF_STR_FMT(g->section));
        int32_t chunk_idx = -1;
        if (is_text) {
            /* Internal PC-relative fixups are patched in place; external and
             * absolute fixups become relocations on an asmsec chunk owned by
             * the synthetic core (emitted via OP_ASM_SECTION_DATA). */
            uint32_t ext_fix[64];
            uint32_t n_ext = 0;
            for (uint32_t i = 0; i < g->nfixups; i++) {
                FsAsmFixup *fx = &g->fixups[i];
                const FsAsmLabel *lab = fx->num > 0 ? NULL : (fx->num == -1 ? fs_asm_find_label(g, fx->sym) : NULL);
                if (fx->dir == -2) {
                    if (!lab || !fx->pc_rel)
                        cf_die((int)cur_line(), "negated external reference '%.*s' in file-scope asm text (unsupported)",
                               CF_STR_FMT(fx->sym));
                    int32_t v = (int32_t)fx->field_off + fx->add - (int32_t)lab->off;
                    for (uint32_t b = 0; b < fx->width; b++)
                        g->bytes[fx->field_off + b] = (uint8_t)((uint32_t)v >> (b * 8));
                    continue;
                }
                if (fx->pc_rel && fx->width == 4) {
                    int64_t target;
                    if (fx->num >= 0) {
                        target = fs_asm_resolve_num(g, fx);
                        if (target < 0)
                            cf_die((int)cur_line(), "undefined numeric label %db in file-scope asm", fx->num);
                    } else if (lab) {
                        target = (int64_t)lab->off;
                    } else {
                        ext_fix[n_ext++] = i;
                        continue;
                    }
                    int32_t v = (int32_t)target - (int32_t)(fx->field_off + 4) + fx->add;
                    fs_asm_store32(g->bytes, fx->field_off, (uint32_t)v);
                    continue;
                }
                ext_fix[n_ext++] = i;   /* external or absolute: chunk reloc */
            }
            if (n_ext) {
                if (g_cf.asmsec_chunk_count >= g_cf.asmsec_chunk_cap) {
                    uint32_t nc = g_cf.asmsec_chunk_cap ? g_cf.asmsec_chunk_cap * 2 : 64;
                    g_cf.asmsec_chunks = realloc(g_cf.asmsec_chunks, nc * sizeof(CfAsmSecChunk));
                    if (!g_cf.asmsec_chunks) cf_die((int)cur_line(), "out of memory");
                    g_cf.asmsec_chunk_cap = nc;
                }
                uint32_t ci = g_cf.asmsec_chunk_count++;
                CfAsmSecChunk *ch = &g_cf.asmsec_chunks[ci];
                memset(ch, 0, sizeof(*ch));
                ch->name_off = 0;   /* text chunk owned by the synthetic core */
                ch->bytes_off = cf_store_literal(g->bytes, g->len);
                ch->len = g->len;
                ch->reloc_start = g_cf.asmsec_reloc_count;
                for (uint32_t e = 0; e < n_ext; e++) {
                    FsAsmFixup *fx = &g->fixups[ext_fix[e]];
                    if (g_cf.asmsec_reloc_count >= g_cf.asmsec_reloc_cap) {
                        uint32_t nc = g_cf.asmsec_reloc_cap ? g_cf.asmsec_reloc_cap * 2 : 64;
                        g_cf.asmsec_relocs = realloc(g_cf.asmsec_relocs, nc * sizeof(CfAsmSecReloc));
                        if (!g_cf.asmsec_relocs) cf_die((int)cur_line(), "out of memory");
                        g_cf.asmsec_reloc_cap = nc;
                    }
                    CfAsmSecReloc *gr = &g_cf.asmsec_relocs[g_cf.asmsec_reloc_count++];
                    memset(gr, 0, sizeof(*gr));
                    gr->chunk = ci;
                    gr->off = fx->field_off;
                    gr->target_chunk = 0xFFFFFFFFu;
                    const FsAsmLabel *lab = fx->num == -1 ? fs_asm_find_label(g, fx->sym) : NULL;
                    if (fx->num == -2) {
                        gr->type = fx->width == 8 ? CF_ASMSEC_ABS64_LABEL : CF_ASMSEC_ABS32_LABEL;
                        gr->sym_kind = CF_ASMSEC_SYM_NONE;
                        gr->target_chunk = ci;
                        gr->target_off = fx->field_off;
                        gr->addend = fx->add;
                    } else if (lab && !fx->pc_rel) {
                        gr->type = fx->width == 8 ? CF_ASMSEC_ABS64_LABEL : CF_ASMSEC_ABS32_LABEL;
                        gr->sym_kind = CF_ASMSEC_SYM_NONE;
                        gr->target_chunk = ci;
                        gr->target_off = lab->off;
                        gr->addend = fx->add;
                    } else if (fx->num >= 0 && !fx->pc_rel) {
                        int64_t occ = fs_asm_resolve_num(g, fx);
                        if (occ < 0)
                            cf_die((int)cur_line(), "undefined numeric label %db in file-scope asm", fx->num);
                        gr->type = fx->width == 8 ? CF_ASMSEC_ABS64_LABEL : CF_ASMSEC_ABS32_LABEL;
                        gr->sym_kind = CF_ASMSEC_SYM_NONE;
                        gr->target_chunk = ci;
                        gr->target_off = (uint32_t)occ;
                        gr->addend = fx->add;
                    } else if (fx->num >= 0) {
                        cf_die((int)cur_line(), "unsupported numeric reference in file-scope asm text");
                    } else {
                        gr->type = fx->pc_rel ? (fx->width == 8 ? CF_ASMSEC_PC64_SYM : CF_ASMSEC_PC32_SYM)
                                              : (fx->width == 8 ? CF_ASMSEC_ABS64_SYM : CF_ASMSEC_ABS32_SYM);
                        gr->sym_kind = 0xFF;
                        gr->sym_id = asm_intern_sym(fx->sym);
                        gr->addend = fx->pc_rel ? fx->add - (int32_t)fx->width : fx->add;
                    }
                    ch->nreloc++;
                }
                chunk_idx = (int32_t)ci;
            }
            if (s_fs_text_count == s_fs_text_cap) {
                uint32_t cap = s_fs_text_cap ? s_fs_text_cap * 2 : 8;
                FsTextFunc *nt = realloc(s_fs_texts, cap * sizeof(*nt));
                if (!nt) cf_die((int)cur_line(), "out of memory in file-scope asm");
                s_fs_texts = nt;
                s_fs_text_cap = cap;
            }
            FsTextFunc *ft = &s_fs_texts[s_fs_text_count++];
            ft->name = g->labels[0].name;
            ft->chunk_idx = chunk_idx;
            ft->bytes = chunk_idx >= 0 ? NULL : g->bytes;   /* chunk holds its own copy */
            ft->len = g->len;
            ft->is_global = fs_asm_name_listed(globals, ng, ft->name) ||
                            cf_synth_find_symbol(SYM_EXTERN, ft->name) >= 0;
            ft->is_weak = fs_asm_name_listed(weaks, nw, ft->name);
            if (chunk_idx < 0) g->bytes = NULL;
            /* Register the core now (Pass A) so Pass B callers bind to it;
             * OP_ASM_FIXED nodes are emitted for it in synth_body_range. */
            int cid = cf_synth_find_symbol(SYM_CORE, ft->name);
            IPCore *c;
            if (cid >= 0) {
                c = &g_cf.cores[cid];
                if (c->is_defined)
                    cf_die((int)cur_line(), "multiple definitions of '%.*s' (file-scope asm)",
                           CF_STR_FMT(ft->name));
            } else {
                if (g_cf.core_count >= MAX_CORES)
                    cf_die((int)cur_line(), "too many functions (file-scope asm)");
                cid = (int)g_cf.core_count++;
                c = &g_cf.cores[cid];
                cf_reset_core(c);
                cf_str_terminate(c->name, ft->name);
                /* Index by the core's name buffer: ft->name slices a group
                 * stable copy freed at flush (see the SYM_GLOBAL site). */
                sym_index_add(SYM_CORE, cid, cf_str_cstr(c->name));
                c->is_static = ft->is_global ? 0 : 1;
                if (ft->is_weak) c->weak = 1;
                int eid = cf_synth_find_symbol(SYM_EXTERN, ft->name);
                if (eid >= 0 && !g_cf.externs[eid].is_var) {
                    c->ret_type = g_cf.externs[eid].ret_type;
                    /* Keep num_params at 0: the sentinel body allocates no
                     * flop slots, and the emitter stages parameters through
                     * them.  no_prototype lets callers pass the C-declared
                     * arity without a check against the core. */
                    c->no_prototype = 1;
                }
            }
            ft->name = cf_str_cstr(c->name);   /* stable buffer, not the freed group copy */
            c->is_defined = 1;
            c->state = CF_CORE_SYNTHESIZED;
            c->no_inline = 1;   /* fixed-byte bodies must not be IR-inlined into callers */
            ft->core_id = cid;
            /* Sentinel body entry: synth_body_range emits the fixed bytes
             * for body_tok == UINT32_MAX, which keeps the core inside the
             * object-IR batching machinery like any C function. */
            {
                FuncBodyInfo *fb = &s_func_bodies[s_func_body_count++];
                memset(fb, 0, sizeof(*fb));
                fb->core_id = cid;
                fb->body_tok = UINT32_MAX;
                fb->body_end = 0;
            }
        } else {
            /* Data group: one global per label, laid out consecutively so
             * each label's address is the group base plus its offset.
             * Internal PC-relative fixups are patched into the bytes first;
             * absolute/external fixup fields are recorded as relocations
             * below and their placeholder bytes are skipped during the
             * per-byte recording so init records do not overlap. */
            for (uint32_t i = 0; i < g->nfixups; i++) {
                FsAsmFixup *fx = &g->fixups[i];
                if (!fx->pc_rel) continue;
                int64_t target;
                if (fx->num >= 0) {
                    target = fs_asm_resolve_num(g, fx);
                    if (target < 0) continue;   /* reported as external below */
                } else {
                    const FsAsmLabel *lab = fs_asm_find_label(g, fx->sym);
                    if (!lab) continue;
                    target = (int64_t)lab->off;
                }
                int64_t v = fx->dir == -2 ? (int64_t)fx->field_off + fx->add - target
                                          : target - (int64_t)(fx->field_off + fx->width) + fx->add;
                for (uint32_t b = 0; b < fx->width; b++)
                    g->bytes[fx->field_off + b] = (uint8_t)((uint64_t)v >> (b * 8));
            }
            bool rodata = fs_str_contains(g->section, "rodata");
            uint32_t sec_off = asm_intern_sym(g->section) + 1;
            uint32_t base = g_cf.data_used;
            uint32_t gv_index[64];
            uint32_t anon_gi = UINT32_MAX;
            uint32_t cursor_off = 0;
            if (!g->nlabels) {
                /* Label-less data group (e.g. a .pci_fixup_header entry):
                 * one anonymous object carries the whole group; the linker
                 * script's __start_/__stop_ symbols address it by section. */
                if (g_cf.global_count >= MAX_GLOBALS) cf_die((int)cur_line(), "too many globals");
                uint32_t gi = g_cf.global_count++;
                anon_gi = gi;
                GlobalVar *gv = &g_cf.globals[gi];
                memset(gv, 0, sizeof(*gv));
                cf_str_terminate(gv->name, fs_anon_name());
                gv->is_static = 1;   /* anonymous: TU-local, never link-visible */
                gv->type = make_type(TY_U8);
                gv->type.is_array = 1;
                gv->type.array_len = g->len;
                if (rodata) gv->type.const_quals |= 1;
                gv->section = sec_off;
                gv->alignment = 1;
                gv->data_off = g_cf.data_used;
                gv->byte_size = g->len;
                gv->has_init = true;
                for (uint32_t k = 0; k < g->len; k++)
                    if (!fs_asm_reloc_field_at(g, k))
                        record_glob_init(gv->data_off + k, MEM_U8, g->bytes[k]);
                g_cf.data_used += g->len ? g->len : 1;
            }
            for (uint32_t li = 0; li < g->nlabels; li++) {
                uint32_t off_i = g->labels[li].off;
                uint32_t size_i;
                if (li == 0 && off_i > 0) {
                    /* Anonymous prefix bytes before the first label. */
                    if (g_cf.global_count >= MAX_GLOBALS) cf_die((int)cur_line(), "too many globals");
                    uint32_t gi = g_cf.global_count++;
                    anon_gi = gi;
                    GlobalVar *gv = &g_cf.globals[gi];
                    memset(gv, 0, sizeof(*gv));
                    cf_str_terminate(gv->name, fs_anon_name());
                    gv->is_static = 1;   /* anonymous prefix: TU-local */
                    gv->type = make_type(TY_U8);
                    gv->type.is_array = 1;
                    gv->type.array_len = off_i;
                    if (rodata) gv->type.const_quals |= 1;
                    gv->section = sec_off;
                    gv->alignment = 1;
                    gv->data_off = g_cf.data_used;
                    gv->byte_size = off_i;
                    gv->has_init = off_i > 0;
                    for (uint32_t k = 0; k < off_i; k++)
                        if (!fs_asm_reloc_field_at(g, k))
                            record_glob_init(gv->data_off + k, MEM_U8, g->bytes[k]);
                    g_cf.data_used += off_i;
                    cursor_off = off_i;
                }
                size_i = (li + 1 < g->nlabels ? g->labels[li + 1].off : g->len) - off_i;
                if (cf_synth_find_symbol(SYM_GLOBAL, g->labels[li].name) >= 0)
                    cf_die((int)cur_line(), "multiple definitions of '%.*s' (file-scope asm)",
                           CF_STR_FMT(g->labels[li].name));
                if (g_cf.global_count >= MAX_GLOBALS) cf_die((int)cur_line(), "too many globals");
                uint32_t gi = g_cf.global_count++;
                gv_index[li] = gi;
                GlobalVar *gv = &g_cf.globals[gi];
                memset(gv, 0, sizeof(*gv));
                cf_str_terminate(gv->name, g->labels[li].name);
                /* Index by the gv->name buffer, not the label slice: the
                 * group's stable copies are freed at flush, and a dangling
                 * entry name later morphs into whatever reuses the chunk
                 * (aliasing a different export's label onto this slot). */
                sym_index_add(SYM_GLOBAL, gi, cf_str_cstr(gv->name));
                gv->type = make_type(TY_U8);
                gv->type.is_array = 1;
                gv->type.array_len = size_i;
                if (rodata) gv->type.const_quals |= 1;
                gv->section = sec_off;
                gv->alignment = 1;
                gv->weak = fs_asm_name_listed(weaks, nw, g->labels[li].name) ? 1 : 0;
                gv->data_off = g_cf.data_used;
                gv->byte_size = size_i;
                gv->has_init = size_i > 0;
                for (uint32_t k = 0; k < size_i; k++)
                    if (!fs_asm_reloc_field_at(g, off_i + k))
                        record_glob_init(gv->data_off + k, MEM_U8, g->bytes[off_i + k]);
                g_cf.data_used += size_i ? size_i : 1;
                (void)cursor_off;
            }
            for (uint32_t i = 0; i < g->nfixups; i++) {
                FsAsmFixup *fx = &g->fixups[i];
                uint8_t mk = fx->width == 8 ? MEM_I64 : fx->width == 4 ? MEM_I32 : fx->width == 2 ? MEM_I16 : MEM_U8;
                const FsAsmLabel *lab = fx->num >= 0 ? NULL : fs_asm_find_label(g, fx->sym);
                if (lab && fx->pc_rel) continue;   /* patched into bytes above */
                if (fx->num >= 0 && fx->pc_rel && fs_asm_resolve_num(g, fx) >= 0)
                    continue;   /* patched into bytes above */
                GlobalInit init = {.data_off = base + fx->field_off, .mem_kind = mk,
                                   .pc_rel = fx->pc_rel ? 1 : 0,
                                   .val = fx->pc_rel ? fx->add - (int32_t)fx->width : fx->add};
                if (fx->num == -2) {
                    /* Lone `.`: the field's own address, anchored at the
                     * global whose segment contains the field. */
                    uint32_t seg_gi = anon_gi;
                    int64_t seg_off = 0;
                    for (uint32_t li = 0; li < g->nlabels; li++) {
                        if (g->labels[li].off <= fx->field_off) {
                            seg_gi = gv_index[li];
                            seg_off = (int64_t)g->labels[li].off;
                        }
                    }
                    if (seg_gi == UINT32_MAX)
                        cf_die((int)cur_line(), "lone '.' before first label in file-scope asm data");
                    init.sym_kind = INIT_GLOBAL;
                    init.sym_id = (uint16_t)seg_gi;
                    init.val = fx->add + (int32_t)((int64_t)fx->field_off - seg_off);
                } else if (fx->dir == -2) {
                    cf_die((int)cur_line(), "negated external reference '%.*s' in file-scope asm (unsupported)",
                           CF_STR_FMT(fx->sym));
                } else if (fx->num >= 0) {
                    int64_t occ = fs_asm_resolve_num(g, fx);
                    if (occ < 0 || fx->pc_rel)
                        cf_die((int)cur_line(), "undefined numeric label %db in file-scope asm", fx->num);
                    /* Absolute ref into this group: anchor at the global
                     * whose segment contains the occurrence. */
                    uint32_t seg_gi = anon_gi;
                    int64_t seg_off = 0;
                    for (uint32_t li = 0; li < g->nlabels; li++) {
                        if ((int64_t)g->labels[li].off <= occ) {
                            seg_gi = gv_index[li];
                            seg_off = (int64_t)g->labels[li].off;
                        }
                    }
                    if (seg_gi == UINT32_MAX)
                        cf_die((int)cur_line(), "numeric label before first label in file-scope asm data");
                    init.sym_kind = INIT_GLOBAL;
                    init.sym_id = (uint16_t)seg_gi;
                    init.val = fx->add + (int32_t)(occ - seg_off);
                } else if (lab) {
                    uint32_t li = (uint32_t)(lab - g->labels);
                    init.sym_kind = INIT_GLOBAL;
                    init.sym_id = (uint16_t)gv_index[li];
                } else if (cf_synth_find_symbol(SYM_GLOBAL, fx->sym) >= 0) {
                    init.sym_kind = INIT_GLOBAL;
                    init.sym_id = (uint16_t)cf_synth_find_symbol(SYM_GLOBAL, fx->sym);
                } else if (cf_synth_find_symbol(SYM_CORE, fx->sym) >= 0) {
                    init.sym_kind = INIT_CORE;
                    init.sym_id = (uint16_t)cf_synth_find_symbol(SYM_CORE, fx->sym);
                } else if (cf_synth_find_symbol(SYM_EXTERN, fx->sym) >= 0) {
                    init.sym_kind = INIT_EXTERN;
                    init.sym_id = (uint32_t)cf_synth_find_symbol(SYM_EXTERN, fx->sym);
                } else {
                    cf_die((int)cur_line(), "file-scope asm references unknown symbol '%.*s'",
                           CF_STR_FMT(fx->sym));
                }
                cf_record_global_initializer(init);
            }
        }
    }
    free(g->bytes);
    g->bytes = NULL;
    for (uint32_t i = 0; i < g->nsym_allocs; i++) free(g->sym_allocs[i]);
    free(g->sym_allocs);
    g->sym_allocs = NULL;
    g->nsym_allocs = g->sym_alloc_cap = 0;
    return materialized;
}

/* Parse one file-scope data-directive item of symbolic form:
 * `sym`, `sym +/- const`, `sym - . [+- const]`, `. - sym [+- const]`, `.`.
 * Records the fixup and pads the field.  Returns false when the item is a
 * plain constant expression for the caller to evaluate. */
static bool fs_asm_data_item_parse(FsAsmGroup *g, CfStr item, uint32_t width);

/* Strip parentheses that only group an additive operand (`(a - .) + 4`,
 * `(. + 4)`): removing them preserves meaning at additive precedence and
 * lets the term parser below see through them. */
static bool fs_asm_data_item(FsAsmGroup *g, CfStr item, uint32_t width) {
    char *buf = malloc(item.len + 1);
    if (!buf) cf_die((int)cur_line(), "out of memory in file-scope asm");
    memcpy(buf, item.ptr, item.len);
    buf[item.len] = 0;
    for (int pass = 0; pass < 4; pass++) {
        bool changed = false;
        size_t len = strlen(buf);
        for (size_t i = 0; i < len; i++) {
            if (buf[i] != '(') continue;
            int depth = 0;
            size_t j = i;
            for (; j < len; j++) {
                if (buf[j] == '(') depth++;
                else if (buf[j] == ')' && --depth == 0) break;
            }
            if (j >= len) break;
            size_t k = j + 1;
            while (k < len && (buf[k] == ' ' || buf[k] == '\t')) k++;
            if (k < len && buf[k] != '+' && buf[k] != '-') continue;
            /* Preceding operator: only strip in additive context.  After a
             * '-' the group's top-level signs must flip (`-(a + b)`). */
            size_t pi = i;
            while (pi > 0 && (buf[pi - 1] == ' ' || buf[pi - 1] == '\t')) pi--;
            char prev = pi ? buf[pi - 1] : 0;
            if (prev && prev != '+' && prev != '-' && prev != '(') continue;
            if (prev == '-') {
                int d2 = 1;
                for (size_t m = i + 1; m < j; m++) {
                    if (buf[m] == '(') d2++;
                    else if (buf[m] == ')') d2--;
                    else if (d2 == 1 && buf[m] == '+') buf[m] = '-';
                    else if (d2 == 1 && buf[m] == '-') buf[m] = '+';
                }
            }
            memmove(buf + i, buf + i + 1, len - i - 1);
            len--;
            memmove(buf + j - 1, buf + j, len - (j - 1));
            len--;
            buf[len] = 0;
            changed = true;
            break;
        }
        if (!changed) break;
    }
    bool ok = fs_asm_data_item_parse(g, cf_str(buf, strlen(buf)), width);
    free(buf);
    return ok;
}

static bool fs_asm_data_item_parse(FsAsmGroup *g, CfStr item, uint32_t width) {
    CfStr e = asm_trim(asm_strip_wrapping_parens(item));
    typedef struct { int sign; int kind; CfStr text; } FsTerm;   /* 1=ident, 2=dot, 0=other */
    FsTerm terms[4];
    int nt = 0;
    size_t i = 0;
    int sign = 1;
    if (i < e.len && (e.ptr[i] == '-' || e.ptr[i] == '+')) {
        sign = e.ptr[i] == '-' ? -1 : 1;
        i++;
    }
    bool ok = true;
    while (i < e.len) {
        while (i < e.len && asm_space(e.ptr[i])) i++;
        if (i >= e.len) break;
        if (nt >= 4) { ok = false; break; }
        if (e.ptr[i] == '.' &&
            (i + 1 >= e.len || e.ptr[i + 1] == '+' || e.ptr[i + 1] == '-' || asm_space(e.ptr[i + 1]))) {
            terms[nt++] = (FsTerm){sign, 2, cf_str(e.ptr + i, 1)};
            i++;
        } else if (isalpha((unsigned char)e.ptr[i]) || e.ptr[i] == '_' || e.ptr[i] == '$' || e.ptr[i] == '.') {
            size_t n = i;
            while (n < e.len && (isalnum((unsigned char)e.ptr[n]) || e.ptr[n] == '_' ||
                                 e.ptr[n] == '$' || e.ptr[n] == '.'))
                n++;
            terms[nt++] = (FsTerm){sign, 1, cf_str(e.ptr + i, n - i)};
            i = n;
        } else {
            size_t n = i;
            unsigned depth = 0;
            while (n < e.len) {
                char ch = e.ptr[n];
                if (depth == 0 && (ch == '+' || ch == '-')) break;
                if (ch == '(') depth++;
                else if (ch == ')') depth--;
                n++;
            }
            terms[nt++] = (FsTerm){sign, 0, cf_str(e.ptr + i, n - i)};
            i = n;
        }
        while (i < e.len && asm_space(e.ptr[i])) i++;
        if (i >= e.len) break;
        if (e.ptr[i] == '+' || e.ptr[i] == '-') {
            sign = e.ptr[i] == '-' ? -1 : 1;
            i++;
            continue;
        }
        ok = false;
        break;
    }
    if (!ok || !nt) return false;
    /* Symbol slices may point into the caller's scratch copy: stabilize. */
    for (int t = 0; t < nt; t++)
        if (terms[t].kind == 1)
            terms[t].text = fs_stable_sym(g, terms[t].text);
    /* Symbolic head length per pattern; the remaining tail must be numeric. */
    int head = 0;
    if (terms[0].kind == 1 && terms[0].sign > 0) {
        if (nt >= 2 && terms[1].kind == 2 && terms[1].sign < 0) head = 2;        /* sym - . */
        else head = 1;                                                            /* sym ... */
    } else if (terms[0].kind == 2 && terms[0].sign > 0) {
        if (nt >= 2 && terms[1].kind == 1 && terms[1].sign < 0) head = 2;        /* . - sym */
        else head = 1;                                                            /* lone . */
    } else {
        return false;
    }
    int64_t tail_const = 0;
    for (int t = head; t < nt; t++) {
        if (terms[t].kind != 0) return false;
        CfStr tx = terms[t].text;
        tail_const += terms[t].sign * fs_asm_const(&tx);
    }
    if (g->nfixups >= sizeof(g->fixups) / sizeof(g->fixups[0]))
        cf_die((int)cur_line(), "too many relocations in file-scope asm");
    if (nt == 1 && terms[0].kind == 1 && terms[0].sign > 0) {
        g->fixups[g->nfixups++] = (FsAsmFixup){terms[0].text, g->len, 0, width, false, -1, 0, 0};
    } else if (nt == 2 && terms[0].kind == 1 && terms[0].sign > 0 && terms[1].kind == 0) {
        g->fixups[g->nfixups++] = (FsAsmFixup){terms[0].text, g->len, (int32_t)tail_const, width, false, -1, 0, 0};
    } else if (nt >= 2 && terms[0].kind == 1 && terms[0].sign > 0 &&
               terms[1].kind == 2 && terms[1].sign < 0) {
        /* sym - . : PC-relative to the field start. */
        g->fixups[g->nfixups++] = (FsAsmFixup){terms[0].text, g->len, (int32_t)(width + tail_const),
                                                width, true, -1, 0, 0};
    } else if (nt >= 2 && terms[0].kind == 2 && terms[0].sign > 0 &&
               terms[1].kind == 1 && terms[1].sign < 0) {
        /* . - sym : negated PC-relative (dir=-2), internal groups only. */
        g->fixups[g->nfixups++] = (FsAsmFixup){terms[1].text, g->len, (int32_t)tail_const,
                                                width, true, -1, -2, 0};
    } else if (terms[0].kind == 2 && terms[0].sign > 0) {
        /* lone `.` (num=-2 sentinel): the field's own address. */
        g->fixups[g->nfixups++] = (FsAsmFixup){{0}, g->len, (int32_t)tail_const, width, false, -2, 0, 0};
    } else {
        return false;
    }
    fs_asm_pad(g, width, 0);
    return true;
}

/* First whitespace-delimited token, also stopping at a comma (section
 * directives carry flags after a comma: `.section .rodata,"a"`). */
static CfStr fs_asm_word(CfStr *text) {
    asm_skip_space(text);
    size_t n = 0;
    while (n < text->len && !asm_space(text->ptr[n]) && text->ptr[n] != ',') n++;
    CfStr w = cf_str(text->ptr, n);
    text->ptr += n;
    text->len -= n;
    return w;
}

static bool fs_asm_is_ident_start(char c) {
    return isalpha((unsigned char)c) || c == '_' || c == '$' || c == '.';
}

/* Find (or create) the group for a section name.  Groups stay open across
 * .pushsection/.popsection excursions so e.g. ANNOTATE_NOENDBR's numeric
 * label and .discard.noendbr data do not split the surrounding .text. */
static FsAsmGroup *fs_asm_group_for(FsAsmGroup *groups, uint32_t *ngroups, CfStr section) {
    /* GAS accepts quoted section names: .section "__ksymtab_strings","a" */
    if (section.len >= 2 && section.ptr[0] == '"' && section.ptr[section.len - 1] == '"')
        section = cf_str(section.ptr + 1, section.len - 2);
    for (uint32_t i = 0; i < *ngroups; i++)
        if (cf_str_eq(groups[i].section, section)) return &groups[i];
    if (*ngroups >= 16) cf_die((int)cur_line(), "too many sections in file-scope asm");
    FsAsmGroup *g = &groups[(*ngroups)++];
    memset(g, 0, sizeof(*g));
    g->section = fs_stable_sym(g, section);
    if (fs_str_contains(section, "ksymtab") ||
        (CF_STR_PREFIX_LIT(section.ptr, section.len, ".discard")))
        g->ksymtab = true;   /* __ksymtab entries are carried by C; .discard.* is objtool-only */
    return g;
}

/* Encode one file-scope asm() block.  Returns true when any group was
 * materialized (false keeps the historical ignore-with-warning path). */
static bool fs_asm_block(CfStr asm_text) {
    if (g_cf.target_arch != ARCH_X64 && g_cf.target_arch != ARCH_X86) {
        /* The operand parser/encoder used here is the x86 one; other
         * targets keep the old behavior for directive-only blocks and die
         * loudly on instructions (handled by the caller pre-check below
         * via any_code detection there). */
    }
    CfStr stack[16];
    uint32_t sp = 0;
    FsAsmGroup groups[16];
    uint32_t ngroups = 0;
    FsAsmGroup *g = fs_asm_group_for(groups, &ngroups, CF_STR_LIT(".text"));
    CfStr globals[32], weaks[32];
    uint32_t nglobals = 0, nweaks = 0;
    FsAsmGroup blk_owner;   /* owns .globl/.weak name copies for the whole block */
    memset(&blk_owner, 0, sizeof(blk_owner));
    bool materialized = false;
    uint8_t pending_prefix = 0;
    CfStr rest = asm_text;
    while (rest.len) {
        CfStr st = asm_trim(asm_statement(&rest));
        if (st.len && st.ptr[0] == '#') continue;
        /* Strip a block comment tail within the statement. */
        for (size_t i = 0; i + 1 < st.len; i++) {
            if (st.ptr[i] == '/' && st.ptr[i + 1] == '*') {
                const char *e = strstr(st.ptr + i + 2, "*/");
                /* Rejoin text after the comment (rare here): keep head. */
                (void)e;
                st.len = i;
                break;
            }
            if (st.ptr[i] == '/' && st.ptr[i + 1] == '/') { st.len = i; break; }
        }
        st = asm_trim(st);
        if (!st.len) continue;
        /* Label definitions at the statement head (possibly several, or
         * one followed by an instruction in the same statement). */
        for (;;) {
            if (st.len && isdigit((unsigned char)st.ptr[0])) {
                size_t n = 0;
                while (n < st.len && isdigit((unsigned char)st.ptr[n])) n++;
                size_t m = n;
                while (m < st.len && asm_space(st.ptr[m])) m++;
                if (m >= st.len || st.ptr[m] != ':' || (m + 1 < st.len && st.ptr[m + 1] == ':')) break;
                if (g->nnumlabels >= sizeof(g->numlabels) / sizeof(g->numlabels[0]))
                    cf_die((int)cur_line(), "too many numeric labels in file-scope asm");
                int32_t num = 0;
                for (size_t i = 0; i < n; i++) num = num * 10 + (st.ptr[i] - '0');
                g->numlabels[g->nnumlabels++] = (FsNumLabel){num, g->len};
                st = asm_trim(cf_str(st.ptr + m + 1, st.len - m - 1));
                if (!st.len) break;
                continue;
            }
            if (!st.len || !fs_asm_is_ident_start(st.ptr[0])) break;
            size_t n = 0;
            while (n < st.len && (isalnum((unsigned char)st.ptr[n]) || st.ptr[n] == '_' ||
                                  st.ptr[n] == '$' || st.ptr[n] == '.'))
                n++;
            size_t m = n;
            while (m < st.len && asm_space(st.ptr[m])) m++;
            if (m >= st.len || st.ptr[m] != ':' || (m + 1 < st.len && st.ptr[m + 1] == ':')) break;
            if (g->nlabels >= sizeof(g->labels) / sizeof(g->labels[0]))
                cf_die((int)cur_line(), "too many labels in file-scope asm");
            g->labels[g->nlabels++] = (FsAsmLabel){fs_stable_sym(g, cf_str(st.ptr, n)), g->len};
            st = asm_trim(cf_str(st.ptr + m + 1, st.len - m - 1));
            if (!st.len) break;
        }
        if (!st.len) continue;
        CfStr mnem = asm_mnemonic(&st);
        if (!mnem.len) continue;
        if (mnem.ptr[0] == '.') {
            if (cf_str_eq(mnem, CF_STR_LIT(".pushsection"))) {
                if (sp < sizeof(stack) / sizeof(stack[0])) stack[sp++] = g->section;
                CfStr nm = fs_asm_word(&st);
                if (nm.len) g = fs_asm_group_for(groups, &ngroups, nm);
            } else if (cf_str_eq(mnem, CF_STR_LIT(".popsection")) || cf_str_eq(mnem, CF_STR_LIT(".previous"))) {
                CfStr nm = sp ? stack[--sp] : CF_STR_LIT(".text");
                g = fs_asm_group_for(groups, &ngroups, nm);
            } else if (cf_str_eq(mnem, CF_STR_LIT(".section"))) {
                CfStr nm = fs_asm_word(&st);
                if (nm.len) g = fs_asm_group_for(groups, &ngroups, nm);
            } else if (cf_str_eq(mnem, CF_STR_LIT(".text")) || cf_str_eq(mnem, CF_STR_LIT(".rodata")) ||
                       cf_str_eq(mnem, CF_STR_LIT(".data")) || cf_str_eq(mnem, CF_STR_LIT(".bss"))) {
                g = fs_asm_group_for(groups, &ngroups, mnem);
            } else if (cf_str_eq(mnem, CF_STR_LIT(".globl")) || cf_str_eq(mnem, CF_STR_LIT(".global"))) {
                CfStr nm = fs_asm_word(&st);
                if (nm.len && nglobals < sizeof(globals) / sizeof(globals[0]))
                    globals[nglobals++] = fs_stable_sym(&blk_owner, nm);
            } else if (cf_str_eq(mnem, CF_STR_LIT(".weak")) || cf_str_eq(mnem, CF_STR_LIT(".weakext"))) {
                CfStr nm = fs_asm_word(&st);
                if (nm.len && nweaks < sizeof(weaks) / sizeof(weaks[0]))
                    weaks[nweaks++] = fs_stable_sym(&blk_owner, nm);
                for (uint32_t i = 0; i < g_cf.fs_alias_count; i++)
                    if (cf_str_eq(cf_str(g_cf.str_pool + g_cf.fs_aliases[i].name_off,
                                         strlen(g_cf.str_pool + g_cf.fs_aliases[i].name_off)), nm))
                        g_cf.fs_aliases[i].weak = true;
            } else if (cf_str_eq(mnem, CF_STR_LIT(".set"))) {
                /* `.set alias, target` (cond_syscall weak aliases): recorded
                 * for the object writer to emit as a defined alias symbol. */
                if (g_cf.target_arch != ARCH_X64)
                    cf_die((int)cur_line(), "file-scope asm .set aliases require x86-64 object output");
                CfStr nm = fs_asm_word(&st);
                asm_skip_space(&st);
                if (!nm.len || !st.len || st.ptr[0] != ',')
                    cf_die((int)cur_line(), "malformed .set directive in file-scope asm");
                st.ptr++;
                st.len--;
                CfStr target = fs_asm_word(&st);
                if (!target.len)
                    cf_die((int)cur_line(), "malformed .set directive in file-scope asm");
                if (g_cf.fs_alias_count == g_cf.fs_alias_cap) {
                    uint32_t cap = g_cf.fs_alias_cap ? g_cf.fs_alias_cap * 2 : 16;
                    CfFsAlias *na = realloc(g_cf.fs_aliases, cap * sizeof(*na));
                    if (!na) cf_die((int)cur_line(), "out of memory in file-scope asm alias");
                    g_cf.fs_aliases = na;
                    g_cf.fs_alias_cap = cap;
                }
                CfFsAlias *al = &g_cf.fs_aliases[g_cf.fs_alias_count++];
                al->name_off = asm_intern_sym(nm);
                al->target_off = asm_intern_sym(target);
                al->weak = fs_asm_name_listed(weaks, nweaks, nm);
            } else if (cf_str_eq(mnem, CF_STR_LIT(".type")) || cf_str_eq(mnem, CF_STR_LIT(".size")) ||
                       cf_str_eq(mnem, CF_STR_LIT(".ident")) || cf_str_eq(mnem, CF_STR_LIT(".file")) ||
                       cf_str_eq(mnem, CF_STR_LIT(".intel_syntax")) || cf_str_eq(mnem, CF_STR_LIT(".att_syntax"))) {
                /* metadata only */
            } else if (cf_str_eq(mnem, CF_STR_LIT(".align")) || cf_str_eq(mnem, CF_STR_LIT(".balign"))) {
                int64_t v = fs_asm_const(&st);
                if (v <= 0 || v > 4096) cf_die((int)cur_line(), "invalid alignment in file-scope asm");
                uint32_t rem = g->len % (uint32_t)v;
                if (rem) fs_asm_pad(g, (uint32_t)v - rem, cf_str_eq(g->section, CF_STR_LIT(".text")) ? 0x90 : 0);
            } else if (cf_str_eq(mnem, CF_STR_LIT(".p2align"))) {
                int64_t v = fs_asm_const(&st);
                if (v < 0 || v > 12) cf_die((int)cur_line(), "invalid alignment in file-scope asm");
                uint32_t align = 1u << (unsigned)v;
                uint32_t rem = g->len % align;
                if (rem) fs_asm_pad(g, align - rem, cf_str_eq(g->section, CF_STR_LIT(".text")) ? 0x90 : 0);
            } else if (cf_str_eq(mnem, CF_STR_LIT(".byte")) || cf_str_eq(mnem, CF_STR_LIT(".short")) ||
                       cf_str_eq(mnem, CF_STR_LIT(".word")) || cf_str_eq(mnem, CF_STR_LIT(".2byte")) ||
                       cf_str_eq(mnem, CF_STR_LIT(".value")) || cf_str_eq(mnem, CF_STR_LIT(".hword")) ||
                       cf_str_eq(mnem, CF_STR_LIT(".long")) || cf_str_eq(mnem, CF_STR_LIT(".4byte")) ||
                       cf_str_eq(mnem, CF_STR_LIT(".int")) || cf_str_eq(mnem, CF_STR_LIT(".quad")) ||
                       cf_str_eq(mnem, CF_STR_LIT(".8byte"))) {
                uint32_t width = (cf_str_eq(mnem, CF_STR_LIT(".byte"))) ? 1
                               : (cf_str_eq(mnem, CF_STR_LIT(".quad")) || cf_str_eq(mnem, CF_STR_LIT(".8byte"))) ? 8
                               : (cf_str_eq(mnem, CF_STR_LIT(".long")) || cf_str_eq(mnem, CF_STR_LIT(".4byte")) ||
                                  cf_str_eq(mnem, CF_STR_LIT(".int"))) ? 4
                               : 2;
                g->any_code = true;
                CfStr items = st;
                while (items.len) {
                    unsigned depth = 0;
                    size_t take = 0;
                    while (take < items.len) {
                        char ch = items.ptr[take];
                        if (ch == '(') depth++;
                        else if (ch == ')') depth--;
                        else if (ch == ',' && depth == 0) break;
                        take++;
                    }
                    CfStr item = asm_trim(cf_str(items.ptr, take));
                    items.ptr += take;
                    items.len -= take;
                    if (items.len) { items.ptr++; items.len--; }
                    if (!item.len) continue;
                    if (isdigit((unsigned char)item.ptr[0])) {
                        size_t n = 0;
                        while (n < item.len && isdigit((unsigned char)item.ptr[n])) n++;
                        if (n < item.len && (item.ptr[n] == 'b' || item.ptr[n] == 'f')) {
                            int32_t num = 0;
                            for (size_t i = 0; i < n; i++) num = num * 10 + (item.ptr[i] - '0');
                            CfStr tail = asm_trim(cf_str(item.ptr + n + 1, item.len - n - 1));
                            int64_t add = 0;
                            bool pc_rel = false;
                            bool dot_tail = false;
                            if (tail.len && tail.ptr[0] == '-') {
                                CfStr t2 = asm_trim(cf_str(tail.ptr + 1, tail.len - 1));
                                if (t2.len && t2.ptr[0] == '.') { dot_tail = true; tail = t2; }
                            }
                            if (dot_tail) {
                                /* `NNb|f - .`: PC-relative to the field start. */
                                pc_rel = true;
                                add = width;
                                tail = asm_trim(cf_str(tail.ptr + 1, tail.len - 1));
                                if (tail.len) {
                                    if (tail.ptr[0] != '+' && tail.ptr[0] != '-')
                                        cf_die((int)cur_line(), "unsupported expression in file-scope asm data directive");
                                    add += fs_asm_const(&tail);
                                }
                            } else if (tail.len) {
                                if (tail.ptr[0] != '+' && tail.ptr[0] != '-')
                                    cf_die((int)cur_line(), "unsupported expression in file-scope asm data directive");
                                add = fs_asm_const(&tail);
                            }
                            if (g->nfixups >= sizeof(g->fixups) / sizeof(g->fixups[0]))
                                cf_die((int)cur_line(), "too many relocations in file-scope asm");
                            g->fixups[g->nfixups++] = (FsAsmFixup){{0}, g->len, (int32_t)add, width, pc_rel,
                                                                    num, item.ptr[n] == 'f' ? 1 : -1, g->nnumlabels};
                            fs_asm_pad(g, width, 0);
                            continue;
                        }
                    }
                    if (fs_asm_data_item(g, item, width)) {
                        /* symbolic item recorded by the helper */
                    } else {
                        int64_t v = fs_asm_const(&item);
                        uint8_t buf[8];
                        for (uint32_t b = 0; b < width; b++) buf[b] = (uint8_t)((uint64_t)v >> (b * 8));
                        fs_asm_put(g, buf, width);
                    }
                }
            } else if (cf_str_eq(mnem, CF_STR_LIT(".asciz")) || cf_str_eq(mnem, CF_STR_LIT(".string")) ||
                       cf_str_eq(mnem, CF_STR_LIT(".ascii"))) {
                bool nul = !cf_str_eq(mnem, CF_STR_LIT(".ascii"));
                asm_skip_space(&st);
                if (!st.len || st.ptr[0] != '"')
                    cf_die((int)cur_line(), "expected string in file-scope asm directive");
                st.ptr++;
                st.len--;
                g->any_code = true;
                while (st.len && st.ptr[0] != '"') {
                    unsigned char ch = (unsigned char)st.ptr[0];
                    st.ptr++;
                    st.len--;
                    if (ch == '\\' && st.len) {
                        char e = st.ptr[0];
                        st.ptr++;
                        st.len--;
                        switch (e) {
                            case 'n': ch = '\n'; break;
                            case 't': ch = '\t'; break;
                            case 'r': ch = '\r'; break;
                            case '0': ch = 0; break;
                            case 'x': {
                                unsigned v = 0;
                                while (st.len && isxdigit((unsigned char)st.ptr[0])) {
                                    char h = st.ptr[0];
                                    v = v * 16 + (unsigned)(h >= 'a' ? h - 'a' + 10 : h >= 'A' ? h - 'A' + 10 : h - '0');
                                    st.ptr++;
                                    st.len--;
                                }
                                ch = (unsigned char)v;
                                break;
                            }
                            default: ch = (unsigned char)e; break;
                        }
                    }
                    fs_asm_put(g, &ch, 1);
                }
                if (nul) fs_asm_pad(g, 1, 0);
            } else if (cf_str_eq(mnem, CF_STR_LIT(".skip")) || cf_str_eq(mnem, CF_STR_LIT(".space")) ||
                       cf_str_eq(mnem, CF_STR_LIT(".zero"))) {
                int64_t v = fs_asm_const(&st);
                if (v < 0 || v > (1 << 20)) cf_die((int)cur_line(), "invalid .skip count in file-scope asm");
                uint8_t fill = 0;
                if (st.len && st.ptr[0] == ',') {
                    st.ptr++;
                    st.len--;
                    fill = (uint8_t)fs_asm_const(&st);
                }
                g->any_code = true;
                fs_asm_pad(g, (uint32_t)v, fill);
            } else if (cf_str_eq(mnem, CF_STR_LIT(".fill"))) {
                int64_t count = fs_asm_const(&st);
                int64_t size = 1, fill = 0;
                if (st.len && st.ptr[0] == ',') { st.ptr++; st.len--; size = fs_asm_const(&st); }
                if (st.len && st.ptr[0] == ',') { st.ptr++; st.len--; fill = fs_asm_const(&st); }
                if (count < 0 || size <= 0 || size > 8 || count * size > (1 << 20))
                    cf_die((int)cur_line(), "invalid .fill in file-scope asm");
                g->any_code = true;
                for (int64_t i = 0; i < count; i++)
                    for (int64_t b = 0; b < size; b++) {
                        uint8_t byte = (uint8_t)((uint64_t)fill >> (b * 8));
                        fs_asm_put(g, &byte, 1);
                    }
            } else {
                cf_die((int)cur_line(), "unsupported file-scope asm directive '%.*s'", CF_STR_FMT(mnem));
            }
            continue;
        }
        /* Standalone prefix word (`rep`, `lock`, segment prefixes). */
        {
            static const struct { const char *n; uint8_t b; } pfx[] = {
                {"rep", 0xF3}, {"repe", 0xF3}, {"repz", 0xF3}, {"repne", 0xF2}, {"repnz", 0xF2}, {"lock", 0xF0},
                {"es", 0x26}, {"cs", 0x2E}, {"ss", 0x36}, {"ds", 0x3E}, {"fs", 0x64}, {"gs", 0x65},
            };
            bool is_pfx = false;
            if (!st.len) {
                for (unsigned i = 0; i < sizeof(pfx) / sizeof(pfx[0]); i++)
                    if (cf_str_eq(mnem, cf_str_cstr(pfx[i].n))) { pending_prefix = pfx[i].b; is_pfx = true; break; }
            }
            if (is_pfx) continue;
        }
        /* Instruction. */
        if (g_cf.target_arch != ARCH_X64 && g_cf.target_arch != ARCH_X86)
            cf_die((int)cur_line(), "file-scope asm instructions are not supported yet");
        g->any_code = true;
        uint8_t insn_size = x86_asm_size(mnem);
        X86AsmArg args[4];
        char *operand_rw[4] = {0};
        unsigned nargs = 0;
        CfStr ot = st;
        while (ot.len) {
            if (nargs == 4) cf_die((int)cur_line(), "too many operands in file-scope asm instruction");
            unsigned depth = 0;
            size_t take = 0;
            while (take < ot.len) {
                char ch = ot.ptr[take];
                if (ch == '(') depth++;
                else if (ch == ')') depth--;
                else if (ch == ',' && depth == 0) break;
                take++;
            }
            CfStr one = asm_trim(cf_str(ot.ptr, take));
            CfStr orig = one;
            /* File-scope asm text is raw assembler input: registers are
             * written %reg (single percent), while the inline-asm operand
             * parser expects the template escape %%reg.  Rewrite single-%
             * register words to the doubled form. */
            {
                char *rw = malloc(one.len * 2 + 2);
                if (!rw) cf_die((int)cur_line(), "out of memory in file-scope asm");
                size_t w = 0;
                for (size_t i = 0; i < one.len;) {
                    if (one.ptr[i] == '%' && (i + 1 >= one.len || one.ptr[i + 1] != '%') &&
                        i + 1 < one.len && isalpha((unsigned char)one.ptr[i + 1])) {
                        size_t n = 0;
                        while (i + 1 + n < one.len &&
                               (isalnum((unsigned char)one.ptr[i + 1 + n]) || one.ptr[i + 1 + n] == '.'))
                            n++;
                        X86AsmArg probe;
                        memset(&probe, 0, sizeof(probe));
                        if (x86_asm_literal_reg(cf_str(one.ptr + i + 1, n), &probe)) {
                            rw[w++] = '%';
                            rw[w++] = '%';
                            memcpy(rw + w, one.ptr + i + 1, n);
                            w += n;
                            i += 1 + n;
                            continue;
                        }
                    }
                    rw[w++] = one.ptr[i++];
                }
                one = cf_str(rw, w);
                operand_rw[nargs] = rw;   /* arg slices point into rw */
                if (!x86_asm_operand(&one, NULL, 0, insn_size, true, &args[nargs]))
                    cf_die((int)cur_line(), "unsupported file-scope asm operand '%.*s'", CF_STR_FMT(orig));
            }
            nargs++;
            ot.ptr += take;
            ot.len -= take;
            if (ot.len) { ot.ptr++; ot.len--; }
        }
        X86AsmInsn insn;
        if (!cf_x64_asm_encode(mnem, args, nargs, &insn))
            cf_die((int)cur_line(), "unsupported file-scope asm instruction '%.*s' (x86-64)",
                   CF_STR_FMT(mnem));
        if (pending_prefix) {
            fs_asm_put(g, &pending_prefix, 1);
            pending_prefix = 0;
        }
        uint32_t ioff = g->len;
        fs_asm_put(g, insn.bytes, insn.len);
        for (unsigned ai = 0; ai < nargs; ai++) {
            X86AsmArg *a = &args[ai];
            if (a->kind == X86A_LABEL && a->sym.len) {
                if (g->nfixups >= sizeof(g->fixups) / sizeof(g->fixups[0]))
                    cf_die((int)cur_line(), "too many relocations in file-scope asm");
                CfStr scopy = fs_stable_sym(g, a->sym);
                g->fixups[g->nfixups++] = (FsAsmFixup){scopy, ioff + insn.len - 4, a->imm, 4, true, -1, 0, 0};
            } else if (a->kind == X86A_LABEL) {
                if (g->nfixups >= sizeof(g->fixups) / sizeof(g->fixups[0]))
                    cf_die((int)cur_line(), "too many relocations in file-scope asm");
                g->fixups[g->nfixups++] = (FsAsmFixup){{0}, ioff + insn.len - 4, 0, 4, true,
                                                       (int32_t)a->imm64, a->imm, g->nnumlabels};
            } else if (a->kind == X86A_MEM && a->rip_rel && a->sym.len) {
                if (g->nfixups >= sizeof(g->fixups) / sizeof(g->fixups[0]))
                    cf_die((int)cur_line(), "too many relocations in file-scope asm");
                CfStr scopy = fs_stable_sym(g, a->sym);
                g->fixups[g->nfixups++] = (FsAsmFixup){scopy, ioff + insn.len - 4, a->imm, 4, true, -1, 0, 0};
            } else if (a->kind == X86A_IMM && a->sym.len) {
                uint32_t width = cf_str_eq(mnem, CF_STR_LIT("movabs")) ? 8 : 4;
                if (g->nfixups >= sizeof(g->fixups) / sizeof(g->fixups[0]))
                    cf_die((int)cur_line(), "too many relocations in file-scope asm");
                CfStr scopy = fs_stable_sym(g, a->sym);
                g->fixups[g->nfixups++] = (FsAsmFixup){scopy, ioff + insn.len - width, a->imm, width, false, -1, 0, 0};
            }
        }
        for (unsigned i = 0; i < nargs; i++) free(operand_rw[i]);
    }
    if (pending_prefix)
        cf_die((int)cur_line(), "dangling prefix in file-scope asm");
    for (uint32_t i = 0; i < ngroups; i++)
        materialized |= fs_asm_flush_group(&groups[i], globals, nglobals, weaks, nweaks);
    for (uint32_t i = 0; i < blk_owner.nsym_allocs; i++) free(blk_owner.sym_allocs[i]);
    free(blk_owner.sym_allocs);
    return materialized;
}

/* Emit a file-scope asm text core's encoded bytes as OP_ASM_FIXED nodes. */
static void fs_asm_emit_body(int core_id) {
    for (uint32_t t = 0; t < s_fs_text_count; t++) {
        FsTextFunc *ft = &s_fs_texts[t];
        if (ft->core_id != core_id) continue;
        if (ft->chunk_idx >= 0) {
            emit_node(OP_ASM_SECTION_DATA, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ft->chunk_idx);
            break;
        }
        for (uint32_t off = 0; off < ft->len;) {
            uint32_t take = ft->len - off > 4 ? 4 : ft->len - off;
            uint32_t imm = 0;
            for (uint32_t b = 0; b < take; b++) imm |= (uint32_t)ft->bytes[off + b] << (b * 8);
            emit_node(OP_ASM_FIXED, 0, (uint8_t)take, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)imm);
            off += take;
        }
        break;
    }
}

/* Template-batch parent: run Pass A (register template decls/bodies)
 * only, leaving Pass B side effects (retention, prune, callsite counts,
 * param consts, object IR) for each forked child to compute fresh over
 * template+TU bodies.  This keeps child synth decisions identical to a
 * standalone compile even when the template prefix is large. */
static bool s_pass_a_only;

static void synth_program_pass(bool check_overflow, bool generated_source) {
    s_par_site_count = 0;
    s_par_reports_used = 0;
    if (g_cf.par_threads) memset(s_par_summary, 0, sizeof(s_par_summary));
    s_in_par_synth = false;
    s_par_body = NULL;
    s_check_overflow = check_overflow;
    s_generated_source = generated_source;
    if (g_cf.batch_child) {
        g_cf.object_ir_batched = cf_batches_object_ir();
        g_cf.partial_object_ir = cf_batches_object_ir();
        reset_synthesis_batch();
    } else {
        cf_reset_ir();
        g_cf.object_ir_batched = cf_batches_object_ir();
        reset_synthesis();
    }
    for (uint32_t i = 0; i < s_fs_text_count; i++) free(s_fs_texts[i].bytes);
    s_fs_text_count = 0;
    if (!g_cf.batch_child) s_fs_anon_seq = 0;
    s_cur_core_id = -1;
    (void)cf_const_expr_in_array_bound(false);

    /* ---- Pass A: Top-level declarations (types, globals, externs, func headers) ---- */
    if (g_cf.objc_mode) objc_class_count = objc_method_count = 0;
    while (peek_kind() != TOK_EOF) {
        if (g_cf.objc_mode && peek_kind() == TOK_OBJC_AT) {
            objc_interface();
            continue;
        }
        if (peek_kind() == TOK_SEMI) { cf_token_pos++; continue; }
        if (cf_is_static_assert()) { cf_parse_static_assert(); continue; }
        if (tok_is_ident_eq(cur_tok(), CF_STR_LIT("asm")) ||
            tok_is_ident_eq(cur_tok(), CF_STR_LIT("__asm__")) ||
            tok_is_ident_eq(cur_tok(), CF_STR_LIT("__asm"))) {
            /* File-scope asm: encoded by fs_asm_block (text stubs become
             * synthetic cores, data blobs become section globals).  Pure
             * __ksymtab directive blocks keep the historical skip: the
             * C-level EXPORT_SYMBOL entries carry the same information. */
            static bool warned_filescope_asm = false;
            cf_token_pos++;
            expect_tok(TOK_LPAREN, "'(' after asm");
            CfStr asm_text = asm_string();
            expect_tok(TOK_RPAREN, "')' after asm string");
            if (peek_kind() == TOK_SEMI) cf_token_pos++;
            if (!fs_asm_block(asm_text) && !warned_filescope_asm) {
                warned_filescope_asm = true;
                fprintf(stderr, "cfabric: warning: ignoring file-scope asm directives "
                                "(EXPORT_SYMBOL section blocks)\n");
            }
            continue;
        }

        if (peek_kind() == TOK_VIRTUAL_EXTERN) {
            const VirtualPrototype *proto = (const VirtualPrototype *)(uintptr_t)cur_tok()->val;
            FnSig sig;
            if (cf_virtual_signature(proto, &sig)) {
                CfStr name = tok_name(cur_tok() + proto->name_token);
                cf_token_pos += proto->token_count;
                register_function_prototype(name, sig, (DeclAttributes){0}, 0);
                continue;
            }
        }

        while (tok_is_ident_eq(cur_tok(), CF_STR_LIT("__extension__")) &&
               g_cf.tokens[cf_token_pos + 1].kind == TOK_KW_TYPEDEF)
            cf_token_pos++;
        if (peek_kind() == TOK_KW_TYPEDEF) {
            cf_parse_typedef_decl();
            continue;
        }

        bool is_ext = false, is_stat = false;
        DeclAttributes common = {0};
        CType base = cf_parse_type_spec_attrs(&is_ext, &is_stat, &common);
        if (peek_kind() == TOK_SEMI) {
            /* Standalone `struct S { ... };`, `union U { ... };`, or `enum E { ... };` */
            cf_token_pos++;
            continue;
        }

        /* A declaration can mix function prototypes and object declarators. */
        for (;;) {
            CType ty = base;
            DeclAttributes attrs = common;
            cf_parse_pointer_stars(&ty, &attrs);
#ifndef CF_EMBED
            uint32_t first_name_token = cf_token_pos;
#endif
            CfStr name;
            CfStr pnames[MAX_CALL_ARGS];
            bool is_fn_ptr_var = false, nested_function = false;
            if (is_fn_ptr_declarator()) {
                CType fpt;
                cf_try_parse_fn_ptr_decl(ty, &name, &fpt, pnames);
                ty = fpt;
                nested_function = is_function_type(ty);
                is_fn_ptr_var = !nested_function;
                if (!name.len) cf_die((int)cur_line(), "expected declaration identifier");
            } else {
                name = cf_parse_declarator_name(&ty, false);
                if (!name.len) cf_die((int)cur_line(), "expected declaration identifier");
        }
        parse_attributes(&attrs);

        if (!is_fn_ptr_var && (peek_kind() == TOK_LPAREN || is_function_type(ty))) {
            if (attrs.thread_local)
                cf_die((int)cur_line(), "_Thread_local requires an object declaration");
            if (attrs.packed)
                cf_die((int)cur_line(), "object alignment attributes require an object declaration");
            /* An alignment attribute on a function (`__function_aligned void
             * abort(void)`) requests entry alignment: recorded on the core
             * (attrs.alignment) and honored by the emitter.  `packed` on a
             * function remains an error. */
            FnSig sig = nested_function ? g_cf.fn_sigs[ty.fn_sig - 1] : cf_parse_fn_parameters(ty, pnames);
            ty = sig.ret_type;
            uint8_t nparams = sig.num_params;
            bool is_va = sig.is_variadic;
            uint32_t asm_label = parse_function_asm_label();
            parse_attributes(&attrs);
            if (asm_label && (is_stat || (peek_kind() != TOK_SEMI && peek_kind() != TOK_COMMA) ||
                              cf_synth_find_symbol(SYM_CORE, name) >= 0))
                cf_die((int)cur_line(), "assembler labels are supported on external function declarations");

            if (is_stat && attrs.weak)
                cf_die((int)cur_line(), "weak function requires external linkage");
            bool list_more = peek_kind() == TOK_COMMA;
            if (peek_kind() == TOK_SEMI || list_more) {
                cf_token_pos++;
                /* Reserve core storage for definitions and internal declarations. */
                if (!is_stat || is_ext) {
                    register_function_prototype(name, sig, attrs, asm_label);
                } else {
                    /* Forward declaration of internal function */
                    int cid = cf_synth_find_symbol(SYM_CORE, name);
                    if (cid < 0) {
                        if (g_cf.core_count >= MAX_CORES) cf_die((int)cur_line(), "too many functions");
                        cid = (int)g_cf.core_count++;
                        IPCore *c = &g_cf.cores[cid];
                        cf_reset_core(c);
                        cf_str_terminate(c->name, name);
                        sym_index_add(SYM_CORE, cid, name);
                        c->ret_type    = ty;
                        c->param_offset = sig.param_offset;
                        c->num_params  = nparams;
                        c->is_variadic = is_va ? 1 : 0;
                        c->no_prototype = sig.no_prototype;
                        c->is_static   = 1;
                    }
                    g_cf.cores[cid].no_inline |= attrs.no_inline;
                    g_cf.cores[cid].inline_hint |= attrs.inline_hint;
                    g_cf.cores[cid].always_inline |= attrs.always_inline;
                    g_cf.cores[cid].is_pure |= attrs.pure;
                    if (attrs.interrupt) {
                        g_cf.cores[cid].is_interrupt = 1;
                        if (attrs.interrupt_kind) g_cf.cores[cid].interrupt_kind = attrs.interrupt_kind;
                        g_cf.cores[cid].no_inline = true;
                    }
                    if (attrs.alignment > g_cf.cores[cid].alignment)
                        g_cf.cores[cid].alignment = attrs.alignment;
                    FnNullability nullability = function_nullability(sig, &attrs);
                    merge_function_nullability(&g_cf.cores[cid].nullability, &nullability);
                }
                if (list_more) continue;
            } else if (peek_kind() == TOK_LBRACE) {
                int cid = cf_synth_find_symbol(SYM_CORE, name);
                int eid = cf_synth_find_symbol(SYM_EXTERN, name);
                if (cf_synth_find_symbol(SYM_GLOBAL, name) >= 0)
                    cf_die((int)cur_line(), "redefinition of '%.*s' as a different kind of symbol",
                           CF_STR_FMT(name));
                if (cid >= 0) {
                    IPCore *old = &g_cf.cores[cid];
                    if (old->is_defined)
                        cf_die((int)cur_line(), "redefinition of function '%.*s'", CF_STR_FMT(name));
                    if (is_stat && !old->is_static)
                        cf_die((int)cur_line(), "static declaration of '%.*s' follows non-static declaration",
                               CF_STR_FMT(name));
                    if (!fn_signature_matches(old->ret_type, old->num_params, old->param_offset,
                                              old->is_variadic != 0, ty, nparams, sig.param_offset,
                                              is_va != 0))
                        cf_die((int)cur_line(), "conflicting types for '%.*s'", CF_STR_FMT(name));
                }
                if (eid >= 0) {
                    ExternFn *ef = &g_cf.externs[eid];
                    if (ef->is_var)
                        cf_die((int)cur_line(), "redefinition of '%.*s' as a different kind of symbol",
                               CF_STR_FMT(name));
                    if (is_stat)
                        cf_die((int)cur_line(), "static declaration of '%.*s' follows non-static declaration",
                               CF_STR_FMT(name));
                    if (!fn_signature_matches(ef->ret_type, ef->num_params, ef->param_offset,
                                              ef->is_variadic != 0, ty, nparams, sig.param_offset,
                                              is_va != 0))
                        cf_die((int)cur_line(), "conflicting types for '%.*s'", CF_STR_FMT(name));
                }
                bool internal = is_stat || (cid >= 0 && g_cf.cores[cid].is_static);
                bool old_no_prototype = sig.no_prototype ||
                    (cid >= 0 && g_cf.cores[cid].no_prototype) ||
                    (eid >= 0 && g_cf.externs[eid].no_prototype);
                if (eid >= 0 && g_cf.externs[eid].asm_label)
                    cf_die((int)cur_line(), "assembler label on a function definition is unsupported");
                uint8_t visibility = cf_merge_visibility(eid >= 0 ? g_cf.externs[eid].visibility : 0,
                                                      attrs.visibility);
                bool is_interrupt = attrs.interrupt || (cid >= 0 && g_cf.cores[cid].is_interrupt != 0);
                if (is_interrupt && g_cf.target_arch != ARCH_RV64 &&
                    g_cf.target_arch != ARCH_RV32 && g_cf.target_arch != ARCH_X64 &&
                    g_cf.target_arch != ARCH_ARM32 && g_cf.target_arch != ARCH_ARM64)
                    cf_die((int)cur_line(),
                           "__attribute__((interrupt)) is not supported for this target yet");
                uint8_t interrupt_kind = attrs.interrupt_kind;
                if (!interrupt_kind && cid >= 0) interrupt_kind = g_cf.cores[cid].interrupt_kind;
                if (is_interrupt && g_cf.target_arch == ARCH_ARM32 && !interrupt_kind)
                    interrupt_kind = 2; /* default: undefined-instruction */
                if (is_interrupt && g_cf.target_arch == ARCH_ARM64 && !interrupt_kind)
                    interrupt_kind = 1; /* default: IRQ */
                if (interrupt_kind && g_cf.target_arch != ARCH_ARM32 &&
                    g_cf.target_arch != ARCH_ARM64)
                    interrupt_kind = 0;
                bool no_inline = attrs.no_inline || is_interrupt ||
                                 (cid >= 0 && g_cf.cores[cid].no_inline) ||
                                 (eid >= 0 && g_cf.externs[eid].no_inline);
                FnNullability nullability = function_nullability(sig, &attrs);
                if (cid >= 0) merge_function_nullability(&nullability, &g_cf.cores[cid].nullability);
                if (eid >= 0) merge_function_nullability(&nullability, &g_cf.externs[eid].nullability);
                /* Preservation below is for a same-TU redeclaration of an
                 * already-registered core.  Capture existence before the
                 * fresh-slot allocation: afterwards cid >= 0 always, and
                 * the reused slot's stale flags (inline_hint etc. from a
                 * previous TU in this process) would leak into this core. */
                /* Preservation below is for a same-TU redeclaration of an
                 * already-registered core.  Capture existence before the
                 * fresh-slot allocation: afterwards cid >= 0 always, and
                 * the reused slot's stale flags (inline_hint etc. from a
                 * previous TU in this process) would leak into this core. */
                bool existed = cid >= 0;
                if (cid < 0) {
                    if (g_cf.core_count >= MAX_CORES) cf_die((int)cur_line(), "too many functions");
                    cid = (int)g_cf.core_count++;
                    sym_index_add(SYM_CORE, cid, name);
                }
                IPCore *c = &g_cf.cores[cid];
                bool inline_hint = attrs.inline_hint || (existed && c->inline_hint);
                bool always_inline = attrs.always_inline || (existed && c->always_inline);
                bool is_pure = attrs.pure || (existed && c->is_pure);
                uint32_t fn_alignment = attrs.alignment;
                if (existed && c->alignment > fn_alignment) fn_alignment = c->alignment;
                if (eid >= 0 && g_cf.externs[eid].alignment > fn_alignment)
                    fn_alignment = g_cf.externs[eid].alignment;
                cf_reset_core(c);
                cf_str_terminate(c->name, name);
                c->ret_type    = ty;
#ifndef CF_EMBED
                c->sret_r10    = (g_cf.target_arch == ARCH_X64 && ty_is_struct(ty));
#endif
                c->param_offset = sig.param_offset;
                c->body_param_offset = cf_save_body_params(pnames, nparams);
                c->num_params  = nparams;
                c->is_variadic = is_va ? 1 : 0;
                c->no_prototype = old_no_prototype;
                c->is_defined  = 1;
                c->state       = CF_CORE_SYNTHESIZED;
                c->is_static  = internal;
                c->private_abi = s_generated_source && internal && nparams &&
                                 cf_str_eq(pnames[0], CF_STR_LIT(CF_TFORTH_RESULT_LENGTH));
                c->visibility = visibility;
                c->no_inline = no_inline;
                c->inline_hint = inline_hint;
                c->always_inline = always_inline;
                c->is_pure = is_pure;
                c->is_interrupt = is_interrupt ? 1 : 0;
                c->interrupt_kind = interrupt_kind;
                c->weak = attrs.weak || (eid >= 0 && g_cf.externs[eid].weak);
                c->extern_inline = is_ext && attrs.inline_hint;
                c->section = attrs.section ? attrs.section
                             : eid >= 0 ? g_cf.externs[eid].section : 0;
                c->alignment = fn_alignment;
                c->nullability = nullability;
#ifndef CF_EMBED
                if (CF_DEBUG && CF_DEBUG->analysis) {
                    /* The declarator returns the actual token's spelling slice. */
                    for (uint32_t t = first_name_token; t < cf_token_pos; t++) {
                        if (g_cf.tokens[t].kind == TOK_IDENT && tok_text(&g_cf.tokens[t]).ptr == name.ptr) {
                            cf_analysis_occurrence((unsigned)cid, t, true);
                            break;
                        }
                    }
                }
#endif

                if (cf_str_eq(name, CF_STR_LIT("main")) || cf_str_eq(name, CF_STR_LIT("kmain"))) {
                    g_cf.main_core_id = cid;
                }

                FuncBodyInfo *fb = &s_func_bodies[s_func_body_count++];
                fb->core_id  = cid;
                fb->body_tok = cf_token_pos;
                fb->param_scope = cf_synth_parameter_scope();
                fb->reachable = false;
                fb->ir_count = 0;

                /* Skip balanced { ... } body */
                int depth = 0;
                while (peek_kind() != TOK_EOF) {
                    if (peek_kind() == TOK_LBRACE) depth++;
                    else if (peek_kind() == TOK_RBRACE) { depth--; cf_token_pos++; if (depth == 0) break; continue; }
                    cf_token_pos++;
                }
                fb->body_end = cf_token_pos;
            } else {
                cf_die((int)cur_line(), "expected ';', ',' or '{' after function header");
            }
            break;
        }

        cf_parse_array_dimensions(&ty, false);
        parse_attributes(&attrs);
        {
            int r = cf_parse_register_asm_label();
            if (r >= 0) attrs.asm_reg = r + 1;
        }
        if (attrs.packed)
            cf_die((int)cur_line(), "packed attribute must be applied to a struct, union or field");
        declare_global_object(ty, name, attrs, is_ext, is_stat);
        if (peek_kind() == TOK_COMMA) {
            cf_token_pos++;
            continue;
        }
        expect_tok(TOK_SEMI, "';' after global declaration");
        break;
        }
    }

    for (uint32_t i = 0; i < s_static_literal_count; i++) {
        GlobalVar *var = &g_cf.globals[s_static_literals[i]];
        cf_token_pos = var->data_off;
        uint32_t align = cf_type_align(var->type);
        var->data_off = (g_cf.data_used + align - 1) & ~(align - 1);
        var->byte_size = parse_glob_init_into(var->data_off, &var->type, false);
        if ((var->byte_size ? var->byte_size : 1) > DATA_ARENA_SIZE - var->data_off)
            cf_die((int)cur_line(), "global data arena overflow");
        g_cf.data_used = var->data_off + (var->byte_size ? var->byte_size : 1);
    }

    if (s_pass_a_only) return;

    /* Synthesize the runtime the program actually calls. Must run before Pass B
     * (expression synthesis resolves the call to a core) and before undefined
     * declarations are turned into externs (these cores are defined). */
    define_runtime_capabilities();

    /* Register undefined function declarations as externs before Pass B. */
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        if (g_cf.cores[i].is_defined || cf_synth_find_symbol(SYM_EXTERN, symbol_name(SYM_CORE, i)) >= 0)
            continue;
        if (g_cf.extern_count >= MAX_EXTERNS) continue;
        {
            uint32_t eid = g_cf.extern_count++;
            ExternFn *ef = &g_cf.externs[eid];
            memset(ef, 0, sizeof(*ef));
            cf_str_terminate(ef->name, symbol_name(SYM_CORE, i));
            sym_index_add(SYM_EXTERN, eid, symbol_name(SYM_CORE, i));
            ef->ret_type   = g_cf.cores[i].ret_type;
            ef->param_offset = g_cf.cores[i].param_offset;
            ef->num_params = g_cf.cores[i].num_params;
            ef->no_prototype = g_cf.cores[i].no_prototype;
            ef->nullability = g_cf.cores[i].nullability;
        }
    }
    /* ---- Pass B: Synthesize every defined IP Core ---- */
    bool compact_object = (g_cf.cli_flags & CLI_HOSTED_OBJ) && !g_cf.par_threads;
    bool batch_object = cf_batches_object_ir();
    if (compact_object) find_object_bodies();
    bool parallel_source = false;
#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
    if (batch_object && cf_arm64_object_source_jobs()) parallel_source = synth_object_source_spans();
#endif
    /* Batch-template children synthesize template bodies too: the parent
     * ran Pass A only, so (like a fresh compile) retention, prune and
     * synth-inline state are all computed here over template+TU bodies. */
    if (!parallel_source)
        synth_body_range(0, s_func_body_count, compact_object, batch_object);

    /* Invalidate constant-parameter records for cores whose address is
     * taken anywhere (indirect calls could pass anything) or that are
     * exported through an asm/C alias. */
    if (g_cf.param_const_count) {
        uint8_t *addr_taken = calloc(g_cf.core_count ? g_cf.core_count : 1, 1);
        if (!addr_taken) cf_die(0, "out of memory in param const tracking");
        for (uint32_t ni = 0; ni < g_cf.node_count; ni++)
            if (g_cf.nodes[ni].op == OP_CORE_ADDR && (uint32_t)g_cf.nodes[ni].imm < g_cf.core_count)
                addr_taken[g_cf.nodes[ni].imm] = 1;
        if (batch_object)
            for (uint32_t ni = 0; ni < s_object_ir_used; ni++)
                if (s_object_ir[ni].op == OP_CORE_ADDR && (uint32_t)s_object_ir[ni].imm < g_cf.core_count)
                    addr_taken[s_object_ir[ni].imm] = 1;
        for (uint32_t i = 0; i < g_cf.global_init_count; i++)
            if (g_cf.global_inits[i].sym_kind == INIT_CORE &&
                g_cf.global_inits[i].sym_id < g_cf.core_count)
                addr_taken[g_cf.global_inits[i].sym_id] = 1;
        for (uint32_t i = 0; i < g_cf.param_const_count; i++) {
            CfParamConst *e = &g_cf.param_consts[i];
            if (e->state != 1) continue;
            /* Library compiles (cf_compile, cf_link_files) expose every
             * defined core by name through cf_get_fn/cf_link_get_fn, static
             * ones included, so no core's callers are known. */
            if (addr_taken[e->core_id] || g_cf.lib_mode) { e->state = 2; continue; }
            for (uint32_t ai = 0; ai < g_cf.fs_alias_count; ai++)
                if (!strcmp(g_cf.str_pool + g_cf.fs_aliases[ai].target_off,
                            g_cf.cores[e->core_id].name)) {
                    e->state = 2;
                    break;
                }
        }
        free(addr_taken);
    }

    /* Cores synthesized only via always_inline expansion at call sites
     * have no remaining call references: prune their standalone bodies
     * (their asm-goto %c relocations are unresolvable out of context). */
    for (uint32_t cid = 0; cid < g_cf.core_count; cid++) {
        if (!g_cf.cores[cid].synth_inlined || !g_cf.cores[cid].is_defined) continue;
        bool referenced = false;
        for (uint32_t ni = 0; ni < g_cf.node_count && !referenced; ni++) {
            const Node *n = &g_cf.nodes[ni];
            if (((n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL) ||
                 n->op == OP_CORE_ADDR) && n->imm == (int32_t)cid)
                referenced = true;
        }
        if (!referenced && batch_object) {
            /* Batched bodies live in the saved IR, not g_cf.nodes. */
            for (uint32_t ni = 0; ni < s_object_ir_used && !referenced; ni++) {
                const Node *n = &s_object_ir[ni];
                if (((n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL) ||
                     n->op == OP_CORE_ADDR) && n->imm == (int32_t)cid)
                    referenced = true;
            }
        }
        if (!referenced) {
            /* A core referenced only from a data initializer (function
             * pointer in a table) still needs its standalone symbol; the
             * INIT_EXTERN->INIT_CORE binding below has not run yet, so
             * match extern initializers by name too. */
            for (uint32_t i = 0; i < g_cf.global_init_count && !referenced; i++) {
                const GlobalInit *init = &g_cf.global_inits[i];
                if (init->sym_kind == INIT_CORE && init->sym_id == cid)
                    referenced = true;
                else if (init->sym_kind == INIT_EXTERN &&
                         cf_str_eq(symbol_name(SYM_EXTERN, init->sym_id),
                                   cf_str_cstr(g_cf.cores[cid].name)))
                    referenced = true;
            }
        }
        if (!referenced) {
            g_cf.cores[cid].is_defined = 0;
            g_cf.cores[cid].state = CF_CORE_PRUNED;
        }
    }

    /* ---- Synthesize any outlined parallel loop bodies ---- */
    if (s_par_site_count > 0) synth_parallel_sites();

    /* Bind initializer addresses after seeing all definitions. Hosted objects
     * resolve data references through linker relocations. */
    for (uint32_t i = 0; i < g_cf.global_init_count; i++) {
        GlobalInit *init = &g_cf.global_inits[i];
        if (init->sym_kind != INIT_EXTERN) continue;
        bool is_var = g_cf.externs[init->sym_id].is_var;
        if (is_var && (g_cf.cli_flags & CLI_HOSTED_OBJ)) continue;
        CfStr name = symbol_name(SYM_EXTERN, init->sym_id);
        int id = cf_synth_find_symbol(is_var ? SYM_GLOBAL : SYM_CORE, name);
        if (id < 0 || (!is_var && !g_cf.cores[id].is_defined)) continue;
        init->sym_kind = is_var ? INIT_GLOBAL : INIT_CORE;
        init->sym_id = (uint16_t)id;
    }

    /* Forward-declared-but-undefined functions were converted to externs
     * earlier; every call node now exists (Pass B is done), so remap the call
     * sites to go through the extern resolver instead of branching to a core
     * with no emitted body. */
    for (uint32_t i = 0; i < g_cf.node_count; i++) {
        Node *n = &g_cf.nodes[i];
        int ei;
        if (n->op == OP_CORE_ADDR && n->aux == 0) {
            /* Address of a function that was declared but is not defined in
             * this translation unit: in --link mode it lives in another TU
             * (or libc), so treat it as an extern reference.  Emitting a
             * fixup for it would patch the address of the *first* core in
             * this TU instead -- which is why taking the address of an extern
             * function used to yield that TU's code base. */
            if (n->imm < 0 || n->imm >= (int32_t)g_cf.core_count) continue;
            if (g_cf.cores[n->imm].is_defined) continue;
            ei = cf_synth_find_symbol(SYM_EXTERN, symbol_name(SYM_CORE, n->imm));
            if (ei >= 0) {
                n->aux = 1;
                n->imm = (int32_t)ei;
            }
            continue;
        }
        if (n->op != OP_CORE_CALL && n->op != OP_CORE_TAIL) continue;
        if (n->imm < 0 || n->imm >= (int32_t)g_cf.core_count) continue;
        if (g_cf.cores[n->imm].is_defined) continue;
        ei = cf_synth_find_symbol(SYM_EXTERN, symbol_name(SYM_CORE, n->imm));
        if (ei >= 0) {
            n->op = OP_EXTERN_CALL;   /* extern tail == plain call + epilogue */
            n->imm = (int32_t)ei;
        }
    }

    cf_function_gc_prepare(true);

    bool preinit_scalars = cf_jit_preinit_scalars();
    uint32_t dynamic_inits = 0;
    if (preinit_scalars) {
        /* The JIT copies TLS objects from the data arena on first access.
         * Populate their pointer and bit-field initializers there too. */
        for (uint32_t i = 0; i < g_cf.global_init_count; i++) {
            const GlobalInit *init = &g_cf.global_inits[i];
            if (init->sym_kind != INIT_VALUE && cf_function_gc_init_live(init->data_off))
                dynamic_inits++;
        }
    } else {
        dynamic_inits = g_cf.global_init_count;
        for (uint32_t i = 0; i < g_cf.global_init_count; i++)
            if (cf_init_is_tls(g_cf.global_inits[i].data_off)) dynamic_inits--;
    }

    /* ---- Emit __cf_init_globals core (covers globals + static function locals!) ---- */
    /* Object mode skips it (the ELF/Mach-O writer carries the initializers),
     * but a JIT link with HOSTED_OBJ batching still executes in-process, so
     * the init core must be emitted and run like in the unbatched path. */
    if (dynamic_inits > 0 &&
        (!(g_cf.cli_flags & CLI_HOSTED_OBJ) || cf_link_active()) &&
        !cf_function_gc_discovering()) {
        /* A TU can carry tens of thousands of inits (header tables); in
         * batched mode split into chunks that fit the 64K-node window,
         * each saved as a synthetic body and run in order at startup. */
        bool batched = cf_batches_object_ir();
        int icid = -1, first_icid = -1, chunk = 0;
        IPCore *ic = NULL;
        for (uint32_t i = 0; i < g_cf.global_init_count; i++) {
            const GlobalInit *init = &g_cf.global_inits[i];
            if (preinit_scalars && init->sym_kind == INIT_VALUE) continue;
            if (!preinit_scalars && cf_init_is_tls(init->data_off)) continue;
            if (!cf_function_gc_init_live(init->data_off)) continue;
            if (batched && icid >= 0 && g_cf.node_count > 60000) {
                emit_node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
                ic->end_node = g_cf.node_count;
                save_synthetic_body(icid);
                icid = -1;
                chunk++;
            }
            if (icid < 0) {
                if (g_cf.core_count >= MAX_CORES) cf_die(0, "too many functions for global initializer");
                icid = (int)g_cf.core_count++;
                ic = &g_cf.cores[icid];
                cf_reset_core(ic);
                CfStr name;
                char nmbuf[32];
                if (chunk == 0) {
                    name = CF_STR_LIT("__cf_init_globals");
                } else {
                    snprintf(nmbuf, sizeof(nmbuf), "__cf_init_globals_%d", chunk);
                    name = cf_str_cstr(nmbuf);
                }
                cf_str_terminate(ic->name, name);
                sym_index_add(SYM_CORE, icid, name);
                ic->ret_type   = make_type(TY_VOID);
                ic->is_defined = 1;
                ic->is_static  = 1; /* reached via noted offsets, never published */
                ic->state      = CF_CORE_SYNTHESIZED;
                ic->start_node = g_cf.node_count;
                if (first_icid < 0) first_icid = icid;
            }
            /* A discarded definition must only initialize its own storage.
             * Values used by the initializer still resolve through the linker. */
            uint16_t ga = emit_node(OP_GLOB_ADDR, FLAG_PURE, 1,
                                    WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)init->data_off);
            uint8_t mk = init->mem_kind;
            if (cf_target_int16() && init->sym_kind == INIT_VALUE &&
                (mk == MEM_I32 || mk == MEM_U32)) {
                /* No 32-bit store: wide `long` globals are
                 * initialised as two little-endian 16-bit words. */
                uint16_t lo = emit_const_int((int16_t)(init->val & 0xFFFF));
                uint16_t hi = emit_const_int((int16_t)(((uint64_t)init->val >> 16) & 0xFFFF));
                emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U16, 0), ga, WIRE_NONE, lo, 0);
                emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U16, 0), ga, WIRE_NONE, hi, 2);
                continue;
            }
            uint16_t vw;
            if (init->sym_kind == INIT_CORE || init->sym_kind == INIT_EXTERN) {
                vw = emit_node(OP_CORE_ADDR, FLAG_PURE, init->sym_kind == INIT_EXTERN,
                               WIRE_NONE, WIRE_NONE, WIRE_NONE, init->sym_id);
                if (init->val)
                    vw = emit_node(OP_ADD, FLAG_PURE, 0, vw, emit_const_int(init->val), WIRE_NONE, 0);
            } else if (init->sym_kind == INIT_STRING) {
                vw = emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                               (int32_t)init->val);
            } else if (init->sym_kind == INIT_GLOBAL) {
                uint32_t id = cf_global_definition(init->sym_id);
                vw = emit_node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                               (int32_t)(g_cf.globals[id].data_off + init->val));
            } else if (init->sym_kind == INIT_LABEL) {
                vw = emit_node(OP_LABEL_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, init->sym_id);
            } else if (init->sym_kind == INIT_MASKED_BYTE) {
                uint16_t old = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_U8, 0),
                                         ga, WIRE_NONE, WIRE_NONE, 0);
                uint16_t keep = mask_wire(old, (uint8_t)~init->sym_id);
                vw = emit_node(OP_OR, FLAG_PURE, 0, keep, emit_const_int(init->val), WIRE_NONE, 0);
            } else if (mk == MEM_F64) {
                vw = emit_const_f64(init->val);
            } else if (mk == MEM_F32) {
                vw = emit_node(OP_CONST, FLAG_PURE | FLAG_FLOAT | FLAG_F32, 0,
                               WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(init->val));
            } else {
                vw = emit_const_int(init->val);
            }
            uint8_t fl = (mk == MEM_F64) ? FLAG_FLOAT : ((mk == MEM_F32) ? (FLAG_FLOAT | FLAG_F32) : 0);
            emit_node(OP_MEM_ST, fl, MEM_AUX(mk, 0), ga, WIRE_NONE, vw, 0);
        }
        if (icid >= 0) {
            emit_node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
            ic->end_node = g_cf.node_count;
            if (batched) save_synthetic_body(icid);
        }
        g_cf.init_core_id = first_icid;
    }

    if (g_cf.cli_flags & CLI_HOSTED_OBJ) {
        for (uint32_t i = 0; i < g_cf.extern_count; i++) {
            ExternFn *external = &g_cf.externs[i];
            if (!external->weak) continue;
            CfStr name = cf_str_cstr(external->name);
            external->weak_undefined =
                cf_synth_find_symbol(SYM_CORE, name) < 0 && cf_synth_find_symbol(SYM_GLOBAL, name) < 0;
        }
    }
    cf_unit_transition(CF_UNIT_SYNTHESIZED);
}

static void synth_with_dependence_checks(bool check_overflow, bool generated_source) {
    uint32_t strings = g_cf.str_used;
    s_par_previous_count = -1;
    synth_program_pass(check_overflow, generated_source);
    if (!s_par_site_count) return;

    /* Only a rejected outline requires source-order re-lowering. */
    bool retry = false;
    s_par_previous_count = (int)s_par_site_count;
    for (uint32_t i = 0; i < s_par_site_count; i++) {
        s_par_previous[i].body = s_par_sites[i].body_pos;
        s_par_previous[i].reason = s_par_sites[i].rejected;
        if (s_par_sites[i].rejected) retry = true;
    }
    if (!retry) return;
    g_cf.str_used = strings;
    synth_program_pass(check_overflow, generated_source);
    for (uint32_t i = 0; i < s_par_site_count; i++) {
        if (!s_par_sites[i].rejected) continue;
        /* Re-lowering can change constant facts at later sites. */
        s_par_previous_count = 0;
        g_cf.str_used = strings;
        synth_program_pass(check_overflow, generated_source);
        break;
    }
}

void cf_synth_program(bool check_overflow, bool generated_source) {
    synth_with_dependence_checks(check_overflow, generated_source);
    if (g_cf.explain_parallel) par_print_reports();
}

void cf_synth_program_decls_only(void) {
    s_pass_a_only = true;
    synth_program_pass(false, false);
    s_pass_a_only = false;
}

#ifdef CF_EMBED
/* Returns the heap memory the C frontend keeps between translation units. */
void cf_embed_synth_release(void) {
    for (int i = 0; s_symbols && i < SYM_COUNT; i++) free(s_symbols[i].entries);
    free(s_enum_values);
    s_enum_values = NULL;
    free(s_scope_parent);
    s_scope_parent = NULL;
    s_scope_capacity = 0;
    free(s_user_lbls);
    s_user_lbls = NULL;
    s_user_lbl_capacity = 0;
    free(s_object_ir);
    s_object_ir = NULL;
    s_object_ir_capacity = 0;
    free(s_call_args);
    s_call_args = NULL;
    s_call_arg_capacity = 0;
    free(s_var_snapshots);
    s_var_snapshots = NULL;
    s_var_snapshot_count = s_var_snapshot_capacity = 0;
    close_all_init_cursors();
    while (s_spare_init_blocks) {
        InitFrameBlock *block = s_spare_init_blocks;
        s_spare_init_blocks = block->next;
        free(block);
    }
}
#endif

#ifdef CF_EMBED
const CfScratch cf_scratch_c_synth[] = {
    CF_SCRATCH_ENTRY(s_func_bodies),
    CF_SCRATCH_ENTRY(s_local_names),
    CF_SCRATCH_ENTRY(s_locals),
    CF_SCRATCH_ENTRY(s_escaped_names),
    CF_SCRATCH_ENTRY(s_switch_labels),
    CF_SCRATCH_ENTRY(s_switch_cases),
    CF_SCRATCH_ENTRY(s_switch_sorted),
    CF_SCRATCH_ENTRY(s_static_literals),
    CF_SCRATCH_ENTRY(s_symbols),
    CF_SCRATCH_ENTRY(s_object_by_core),
    CF_SCRATCH_ENTRY(s_object_queue),
    {NULL, 0}
};
#endif

#ifndef CF_EMBED
/* Reuse the frontend's actual function definitions and existing source map.
 * The location is the opening brace, not an inferred identifier column. */
void cf_analyze_c_functions(CfFunctionVisitor function, void *user) {
    if (!function || !CF_DEBUG) return;
    for (uint32_t i = 0; i < s_func_body_count; i++) {
        const FuncBodyInfo *body = &s_func_bodies[i];
        cf_debug_at(body->body_tok, g_cf.tokens[body->body_tok].line);
        CfLocation loc = CF_DEBUG->current;
        if (loc.file && loc.line)
            function((unsigned)body->core_id, g_cf.cores[body->core_id].name, CF_DEBUG->files[loc.file - 1], loc.line, user);
    }
}
#endif
