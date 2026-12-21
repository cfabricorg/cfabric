#include "checked.h"
#include "cfabric.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>

enum { MOVE_OWNER, RELEASE_EARLY, INPUT, RESULT, OWNER, MOVED, REF, NEW_REF };

#define COUNT(array) (sizeof(array) / sizeof((array)[0]))
#define CONST(line, dest, value) {{line, 1}, CF_CHECKED_CONST, dest, {.constant = value}}
#define FROM(line, op, dest, place) {{line, 1}, op, dest, {.source = place}}
#define BORROW(line, dest, owner, id) {{line, 1}, CF_CHECKED_BORROW, dest, {.borrow = {owner, id}}}
#define END(line, id) {{line, 1}, CF_CHECKED_END_LOAN, WIRE_NONE, {.loan = id}}
#define RELEASE(line, owner) {{line, 1}, CF_CHECKED_RELEASE, owner, {0}}
#define ALLOC(line, owner, yes, no) {{line, 1}, CF_CHECKED_ALLOC, owner, yes, no, 0}
#define BRANCH(line, choice, yes, no) {{line, 1}, CF_CHECKED_BRANCH, choice, yes, no, 0}
#define RETURN(line) {{line, 1}, CF_CHECKED_RETURN, RESULT, 0, 0, 0}

static const CfCheckedPlace places[] = {
    {CF_STR_LIT("move_owner"), CF_CHECKED_BOOL},
    {CF_STR_LIT("release_early"), CF_CHECKED_BOOL},
    {CF_STR_LIT("input"), CF_CHECKED_I64},
    {CF_STR_LIT("result"), CF_CHECKED_I64},
    {CF_STR_LIT("owner"), CF_CHECKED_OWNED_I64},
    {CF_STR_LIT("moved"), CF_CHECKED_OWNED_I64},
    {CF_STR_LIT("ref"), CF_CHECKED_EXCLUSIVE_I64},
    {CF_STR_LIT("new_ref"), CF_CHECKED_SHARED_I64},
};
static const uint16_t order[] = {MOVED, OWNER};
static const CfCheckedOp ops[] = {
    CONST(1, RESULT, -1),
    BORROW(3, REF, OWNER, 0),
    FROM(4, CF_CHECKED_STORE, REF, INPUT),
    FROM(5, CF_CHECKED_LOAD, RESULT, REF),
    END(6, 0),
    FROM(8, CF_CHECKED_MOVE, MOVED, OWNER),
    RELEASE(10, MOVED),
};
static const CfCheckedBlock blocks[] = {
    {0, 1, ALLOC(2, OWNER, 1, 5)},
    {1, 4, BRANCH(7, MOVE_OWNER, 2, 4)},
    {5, 1, BRANCH(9, RELEASE_EARLY, 3, 5)},
    {6, 1, {{11, 1}, CF_CHECKED_GOTO, 0, 5, 0, 0}},
    {7, 0, RETURN(12)},
    {7, 0, RETURN(13)},
};
static const CfCheckedFunction conditional = {
    .name = "checked_heap", .places = places, .blocks = blocks, .ops = ops,
    .place_count = COUNT(places), .param_count = 3, .block_count = COUNT(blocks), .op_count = COUNT(ops),
    .result = CF_CHECKED_I64, .drop_order = order, .drop_count = COUNT(order), .loan_count = 1,
};

enum { KEEP_ALIAS, STRONG_INPUT, STRONG_RESULT, STRONG, ALIAS_REF, MOVED_REF, STRONG_VIEW };
static const CfCheckedPlace strong_places[] = {
    {CF_STR_LIT("keep_alias"), CF_CHECKED_BOOL}, {CF_STR_LIT("input"), CF_CHECKED_I64},
    {CF_STR_LIT("result"), CF_CHECKED_I64}, {CF_STR_LIT("owner"), CF_CHECKED_STRONG_I64},
    {CF_STR_LIT("alias"), CF_CHECKED_STRONG_I64}, {CF_STR_LIT("moved"), CF_CHECKED_STRONG_I64},
    {CF_STR_LIT("view"), CF_CHECKED_SHARED_I64},
};
static const uint16_t strong_order[] = {MOVED_REF, ALIAS_REF, STRONG};
static const CfCheckedOp strong_ops[] = {
    CONST(1, STRONG_RESULT, -1),
    FROM(4, CF_CHECKED_RETAIN, ALIAS_REF, STRONG),
    RELEASE(5, STRONG),
    FROM(6, CF_CHECKED_MOVE, MOVED_REF, ALIAS_REF),
    BORROW(7, STRONG_VIEW, MOVED_REF, 0),
    FROM(8, CF_CHECKED_LOAD, STRONG_RESULT, STRONG_VIEW),
};
static const CfCheckedBlock strong_blocks[] = {
    {0, 1, {{2, 1}, CF_CHECKED_ALLOC_STRONG, STRONG, 1, 3, STRONG_INPUT}},
    {1, 0, BRANCH(3, KEEP_ALIAS, 2, 3)},
    {1, 5, {{9, 1}, CF_CHECKED_GOTO, 0, 3, 0, 0}},
    {6, 0, {{10, 1}, CF_CHECKED_RETURN, STRONG_RESULT, 0, 0, 0}},
};
static const CfCheckedFunction strong = {
    .name = "checked_strong", .places = strong_places, .blocks = strong_blocks, .ops = strong_ops,
    .place_count = COUNT(strong_places), .param_count = 2,
    .block_count = COUNT(strong_blocks), .op_count = COUNT(strong_ops),
    .result = CF_CHECKED_I64, .drop_order = strong_order, .drop_count = COUNT(strong_order),
    .loan_count = 1, .infer_loan_ends = true,
};

static const CfCheckedOp replacement_ops[] = {
    CONST(1, RESULT, -1),
    BORROW(3, REF, OWNER, 0),
    FROM(4, CF_CHECKED_STORE, REF, INPUT),
    END(5, 0),
    RELEASE(6, OWNER),
    BORROW(8, NEW_REF, OWNER, 1),
    FROM(9, CF_CHECKED_LOAD, RESULT, NEW_REF),
    END(10, 1),
};
static const CfCheckedBlock replacement_blocks[] = {
    {0, 1, ALLOC(2, OWNER, 1, 3)},
    {1, 4, ALLOC(7, OWNER, 2, 3)},
    {5, 3, RETURN(11)},
    {8, 0, RETURN(12)},
};
static const CfCheckedFunction replacement = {
    .name = "checked_replace_heap", .places = places, .blocks = replacement_blocks, .ops = replacement_ops,
    .place_count = COUNT(places), .param_count = 3,
    .block_count = COUNT(replacement_blocks), .op_count = COUNT(replacement_ops),
    .result = CF_CHECKED_I64, .drop_order = order, .drop_count = COUNT(order), .loan_count = 2,
};

enum { INDEX, COUNT_IN, COUNT_OUT, VALUE, ZERO, SLICE, NEXT, WRITE_VIEW, READ_VIEW, ALIAS };
static const CfCheckedPlace slice_places[] = {
    {CF_STR_LIT("index"), CF_CHECKED_I64}, {CF_STR_LIT("count_in"), CF_CHECKED_I64},
    {CF_STR_LIT("count_out"), CF_CHECKED_I64}, {CF_STR_LIT("value"), CF_CHECKED_I64},
    {CF_STR_LIT("zero"), CF_CHECKED_I64}, {CF_STR_LIT("slice"), CF_CHECKED_OWNED_SLICE_I64},
    {CF_STR_LIT("next"), CF_CHECKED_OWNED_SLICE_I64}, {CF_STR_LIT("write_view"), CF_CHECKED_EXCLUSIVE_SLICE_I64},
    {CF_STR_LIT("read_view"), CF_CHECKED_SHARED_SLICE_I64}, {CF_STR_LIT("alias"), CF_CHECKED_SHARED_SLICE_I64},
};
static const uint16_t slice_order[] = {NEXT, SLICE};
static const CfCheckedOp slice_ops[] = {
    CONST(1, VALUE, -1), CONST(2, ZERO, 0),
    CONST(4, VALUE, 42),
    BORROW(5, WRITE_VIEW, SLICE, 0),
    {{6, 1}, CF_CHECKED_STORE_INDEX, WRITE_VIEW, {.indexed = {.place = VALUE, .index = ZERO}}},
    END(7, 0),
    FROM(8, CF_CHECKED_MOVE, NEXT, SLICE),
    BORROW(11, READ_VIEW, NEXT, 1),
    FROM(12, CF_CHECKED_COPY, ALIAS, READ_VIEW),
    {{13, 1}, CF_CHECKED_LOAD_INDEX, VALUE, {.indexed = {.place = ALIAS, .index = INDEX}}},
    END(14, 1),
};
static const CfCheckedBlock slice_blocks[] = {
    {0, 2, {{3, 1}, CF_CHECKED_ALLOC_SLICE, SLICE, 1, 5, COUNT_IN}},
    {2, 5, {{9, 1}, CF_CHECKED_RESIZE_SLICE, NEXT, 2, 3, COUNT_OUT}},
    {7, 0, {{10, 1}, CF_CHECKED_GOTO, 0, 4, 0, 0}},
    {7, 0, {{10, 1}, CF_CHECKED_GOTO, 0, 4, 0, 0}},
    {7, 4, {{15, 1}, CF_CHECKED_RETURN, VALUE, 0, 0, 0}},
    {11, 0, {{16, 1}, CF_CHECKED_RETURN, VALUE, 0, 0, 0}},
};
static const CfCheckedFunction slices = {
    .name = "checked_slice", .places = slice_places, .blocks = slice_blocks, .ops = slice_ops,
    .place_count = COUNT(slice_places), .param_count = 3,
    .block_count = COUNT(slice_blocks), .op_count = COUNT(slice_ops),
    .result = CF_CHECKED_I64, .drop_order = slice_order, .drop_count = COUNT(slice_order), .loan_count = 2,
};

enum { MOVE_FIELD, FIELD_INPUT, FIELD_RESULT, A_LEFT, A_RIGHT, B_LEFT, B_RIGHT, EXTRA, LREF, RREF, SIBLING };
static const CfCheckedPlace field_places[] = {
    {CF_STR_LIT("move_field"), CF_CHECKED_BOOL}, {CF_STR_LIT("input"), CF_CHECKED_I64},
    {CF_STR_LIT("result"), CF_CHECKED_I64},
    {CF_STR_LIT("a.left"), CF_CHECKED_OWNED_I64}, {CF_STR_LIT("a.right"), CF_CHECKED_OWNED_I64},
    {CF_STR_LIT("b.left"), CF_CHECKED_OWNED_I64}, {CF_STR_LIT("b.right"), CF_CHECKED_OWNED_I64},
    {CF_STR_LIT("extra"), CF_CHECKED_OWNED_I64}, {CF_STR_LIT("left_ref"), CF_CHECKED_EXCLUSIVE_I64},
    {CF_STR_LIT("right_ref"), CF_CHECKED_EXCLUSIVE_I64}, {CF_STR_LIT("sibling"), CF_CHECKED_SHARED_I64},
};
static const CfCheckedAggregate field_structs[] = {
    {CF_STR_LIT("a"), A_LEFT, 2},
    {CF_STR_LIT("b"), B_LEFT, 2},
};
static const uint16_t field_drops[] = {EXTRA, B_RIGHT, B_LEFT, A_RIGHT, A_LEFT};
static const CfCheckedOp field_ops[] = {
    CONST(1, FIELD_RESULT, -1),
    BORROW(4, LREF, A_LEFT, 0), BORROW(5, RREF, A_RIGHT, 1),
    FROM(6, CF_CHECKED_STORE, LREF, FIELD_INPUT), FROM(7, CF_CHECKED_STORE, RREF, FIELD_INPUT),
    END(8, 1), END(9, 0),
    FROM(11, CF_CHECKED_MOVE, EXTRA, A_LEFT),
    FROM(13, CF_CHECKED_MOVE_FIELDS, 1, 0),
    BORROW(14, SIBLING, A_RIGHT, 2), FROM(15, CF_CHECKED_LOAD, FIELD_RESULT, SIBLING), END(16, 2),
};
static const CfCheckedBlock field_blocks[] = {
    {0, 1, ALLOC(2, A_LEFT, 1, 6)},
    {1, 0, ALLOC(3, A_RIGHT, 2, 6)},
    {1, 6, BRANCH(10, MOVE_FIELD, 3, 4)},
    {7, 1, ALLOC(12, A_LEFT, 4, 5)},
    {8, 1, {{13, 1}, CF_CHECKED_RETURN, FIELD_INPUT, 0, 0, 0}},
    {9, 3, {{17, 1}, CF_CHECKED_RETURN, FIELD_RESULT, 0, 0, 0}},
    {12, 0, {{18, 1}, CF_CHECKED_RETURN, FIELD_RESULT, 0, 0, 0}},
};
static const CfCheckedFunction fields = {
    .name = "checked_struct_fields", .places = field_places, .blocks = field_blocks, .ops = field_ops,
    .place_count = COUNT(field_places), .param_count = 2, .block_count = COUNT(field_blocks),
    .op_count = COUNT(field_ops), .result = CF_CHECKED_I64, .loan_count = 3,
    .drop_order = field_drops, .drop_count = COUNT(field_drops),
    .aggregates = field_structs, .aggregate_count = COUNT(field_structs),
};
static CfCheckedScratch scratch;

static CfCheckedError reject(const CfCheckedFunction *fn, const char *message, uint32_t line) {
    CfCheckedError error;
    assert(!cf_checked_verify(fn, &scratch, &error));
    if (strcmp(error.message, message) || error.span.line != line)
        fprintf(stderr, "%s:%u: %s (expected %u: %s)\n", fn->name, error.span.line, error.message, line, message);
    assert(!strcmp(error.message, message) && error.span.line == line);
    return error;
}

static void check_fields(void) {
    CfCheckedFunction fn = fields;
    CfCheckedOp work[COUNT(field_ops)];
    CfCheckedBlock cfg[COUNT(field_blocks)];
    memcpy(work, field_ops, sizeof(work));
    memcpy(cfg, field_blocks, sizeof(cfg));
    fn.ops = work;
    fn.blocks = cfg;
    assert(cf_checked_verify(&fn, &scratch, NULL));

    cfg[3].term = (CfCheckedTerm){{12, 1}, CF_CHECKED_GOTO, 0, 4, 0, 0};
    CfCheckedError error = reject(&fn, "read of possibly moved-from place", 13);
    assert(error.move_span.line == 11 && cf_str_eq(error.place, CF_STR_LIT("a.left")));
    cfg[3] = field_blocks[3];

    work[2].value.borrow.place = A_LEFT;
    assert(reject(&fn, "access conflicts with an active loan", 5).loan_span.line == 4);
    work[2] = field_ops[2];

    CfCheckedAggregate overlap[] = {field_structs[0], field_structs[1]};
    overlap[1].first_field = A_RIGHT;
    fn.aggregates = overlap;
    reject(&fn, "aggregate fields must be disjoint value places", 0);
}

static void check_ownership(void) {
    CfCheckedFunction fn = conditional;
    CfCheckedOp work[COUNT(ops)];
    CfCheckedBlock cfg[COUNT(blocks)];
    memcpy(work, ops, sizeof(work));
    memcpy(cfg, blocks, sizeof(cfg));
    fn.ops = work;
    fn.blocks = cfg;
    assert(cf_checked_verify(&fn, &scratch, NULL));

    static const char conflict[] = "access conflicts with an active loan";
    work[2] = (CfCheckedOp)RELEASE(4, OWNER);
    assert(reject(&fn, conflict, 4).loan_span.line == 3);
    work[2] = (CfCheckedOp)FROM(4, CF_CHECKED_MOVE, MOVED, OWNER);
    assert(reject(&fn, conflict, 4).loan_span.line == 3);
    work[2] = ops[2];
    work[4] = (CfCheckedOp)CONST(6, RESULT, 0);
    cfg[1].term = (CfCheckedTerm)RETURN(7);
    assert(reject(&fn, conflict, 7).loan_span.line == 3);
    work[4] = ops[4];
    cfg[1] = blocks[1];

    work[5].opcode = CF_CHECKED_COPY;
    reject(&fn, "owning places require a move between owners", 8);
    work[5] = ops[5];
    work[0] = (CfCheckedOp)CONST(1, OWNER, 0);
    reject(&fn, "cannot construct a heap owner from a constant", 1);
    work[0] = ops[0];
    work[6] = (CfCheckedOp)RELEASE(10, OWNER);
    assert(reject(&fn, "read of possibly moved-from place", 10).move_span.line == 8);
    work[6] = ops[6];

    /* A failed allocation cannot supply an owner along either a sole edge or a join. */
    cfg[0].term.otherwise = 3;
    cfg[2].term.target = 5;
    work[6] = (CfCheckedOp)RELEASE(10, OWNER);
    assert(!reject(&fn, "read of possibly uninitialized place", 10).move_span.line);
    cfg[2] = blocks[2];
    work[6] = (CfCheckedOp)RELEASE(10, MOVED);
    reject(&fn, "read of possibly uninitialized place", 10);
    cfg[0] = blocks[0];
    work[6] = ops[6];

    cfg[1].term = (CfCheckedTerm)ALLOC(7, OWNER, 2, 4);
    reject(&fn, "allocation would replace a possibly live owner", 7);
    cfg[1] = blocks[1];
    cfg[4].term.value = OWNER;
    reject(&fn, "cannot return a local heap owner", 12);
    cfg[4] = blocks[4];
    fn.drop_count = 0;
    reject(&fn, "heap owner must be a local listed for cleanup", 0);
}

static void check_replacement(void) {
    CfCheckedFunction fn = replacement;
    CfCheckedOp work[COUNT(replacement_ops)];
    memcpy(work, replacement_ops, sizeof(work));
    fn.ops = work;
    assert(cf_checked_verify(&fn, &scratch, NULL));
    work[6].value.source = REF;
    assert(reject(&fn, "use of a reference after its loan ended", 9).loan_span.line == 3);
    work[6] = replacement_ops[6];
    work[5] = (CfCheckedOp)RELEASE(8, OWNER);
    work[6] = (CfCheckedOp)RELEASE(9, OWNER);
    fn.loan_count = 1;
    work[7] = (CfCheckedOp)CONST(10, RESULT, 0);
    assert(reject(&fn, "read of possibly released owner", 9).release_span.line == 8);
}

static void check_slices(void) {
    CfCheckedFunction fn = slices;
    CfCheckedOp work[COUNT(slice_ops)];
    CfCheckedBlock cfg[COUNT(slice_blocks)];
    memcpy(work, slice_ops, sizeof(work));
    memcpy(cfg, slice_blocks, sizeof(cfg));
    fn.ops = work;
    fn.blocks = cfg;
    assert(cf_checked_verify(&fn, &scratch, NULL));
    work[6] = (CfCheckedOp)RELEASE(8, SLICE);
    work[5] = (CfCheckedOp)CONST(7, ZERO, 0);
    assert(reject(&fn, "access conflicts with an active loan", 8).loan_span.line == 5);
    cfg[1].term.value = SLICE;
    work[6] = (CfCheckedOp)CONST(8, ZERO, 0);
    assert(reject(&fn, "access conflicts with an active loan", 9).loan_span.line == 5);
}

static struct {
    void *live;
    void *cells[3];
    unsigned attempts, releases, fail_attempt;
    uint64_t last_place;
    int64_t last_value;
    uint64_t released_places;
} trace;

static void *allocate_cell(size_t bytes) {
    assert((bytes == sizeof(int64_t) || bytes == 2 * sizeof(int64_t)) && !trace.live);
    if (++trace.attempts == trace.fail_attempt) return NULL;
    for (size_t i = 0; i < COUNT(trace.cells); i++) {
        if (trace.cells[i]) continue;
        trace.cells[i] = malloc(bytes);
        assert(trace.cells[i]);
        memset(trace.cells[i], 0xa5, bytes);
        return trace.cells[i];
    }
    abort();
}

static void release_cell(void *address, uint64_t place) {
    assert(address && place < 64);
    if (address == trace.live) {
        trace.live = NULL;
    } else {
        size_t i = 0;
        while (i < COUNT(trace.cells) && trace.cells[i] != address) i++;
        assert(i < COUNT(trace.cells));
        trace.cells[i] = NULL;
    }
    trace.last_value = *(int64_t *)address;
    trace.last_place = place;
    trace.releases++;
    trace.released_places |= UINT64_C(1) << place;
    free(address);
}

static void *resize_slice(void *address, size_t old_bytes, size_t bytes) {
    assert(address == trace.live && bytes && bytes % sizeof(int64_t) == 0);
    if (++trace.attempts == trace.fail_attempt) return NULL;
    void *result = realloc(address, bytes);
    if (!result) return NULL;
    if (bytes > old_bytes) memset((char *)result + old_bytes, 0, bytes - old_bytes);
    trace.live = result;
    return result;
}

enum { ALLOCATOR, RELEASER, RESIZER };

static uint16_t literal(int64_t value) {
    return cf_ir_append(OP_CONST, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(value));
}

static void argument(uint8_t index, uint16_t wire) {
    uint16_t arg = cf_ir_append(OP_ARG, 0, index, wire, WIRE_NONE, WIRE_NONE, 8);
    g_cf.nodes[arg].next = WIRE_NONE;
}

static uint16_t emit_alloc(IPCore *core, uint32_t bytes, void *context) {
    (void)context;
    core->has_calls = true;
    argument(0, literal(bytes));
    return cf_ir_append(OP_EXTERN_CALL, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, ALLOCATOR);
}

static void emit_release(IPCore *core, uint16_t place, uint16_t address, void *context) {
    (void)context;
    core->has_calls = true;
    uint16_t id = literal(place);
    argument(0, address);
    argument(1, id);
    cf_ir_append(OP_EXTERN_CALL, 0, 2, WIRE_NONE, WIRE_NONE, WIRE_NONE, RELEASER);
}

static uint16_t emit_resize(IPCore *core, uint16_t address, uint16_t old_bytes, uint16_t bytes, void *context) {
    (void)context;
    core->has_calls = true;
    argument(0, address);
    argument(1, old_bytes);
    argument(2, bytes);
    return cf_ir_append(OP_EXTERN_CALL, 0, 3, WIRE_NONE, WIRE_NONE, WIRE_NONE, RESIZER);
}

static const CfCheckedDropHook hook = {
    .emit = emit_release, .max_nodes = 4, .allocate = emit_alloc, .max_alloc_nodes = 3,
    .resize = emit_resize, .max_resize_nodes = 4,
};

static void register_hooks(void) {
    CType pointer = {.base = TY_VOID, .ptr_depth = 1}, integer = {.base = TY_U64};
    g_cf.externs[ALLOCATOR] = (ExternFn){
        .name = "checked_test_allocate", .ret_type = pointer, .num_params = 1,
        .param_offset = cf_reserve_param_types(1), .resolved_addr = (void *)allocate_cell,
    };
    g_cf.param_types[g_cf.externs[ALLOCATOR].param_offset] = integer;
    g_cf.externs[RELEASER] = (ExternFn){
        .name = "checked_test_release", .ret_type = {.base = TY_VOID}, .num_params = 2,
        .param_offset = cf_reserve_param_types(2), .resolved_addr = (void *)release_cell,
    };
    g_cf.param_types[g_cf.externs[RELEASER].param_offset] = pointer;
    g_cf.param_types[g_cf.externs[RELEASER].param_offset + 1] = integer;
    g_cf.externs[RESIZER] = (ExternFn){
        .name = "checked_test_resize", .ret_type = pointer, .num_params = 3,
        .param_offset = cf_reserve_param_types(3), .resolved_addr = (void *)resize_slice,
    };
    g_cf.param_types[g_cf.externs[RESIZER].param_offset] = pointer;
    g_cf.param_types[g_cf.externs[RESIZER].param_offset + 1] = integer;
    g_cf.param_types[g_cf.externs[RESIZER].param_offset + 2] = integer;
    g_cf.extern_count = 3;
}

static void reset_trace(unsigned fail_attempt) {
    assert(!trace.live);
    for (size_t i = 0; i < COUNT(trace.cells); i++) assert(!trace.cells[i]);
    memset(&trace, 0, sizeof(trace));
    trace.fail_attempt = fail_attempt;
}

static void *jit_fn(const char *name) {
    if (!name || !g_cf.jit_buf) return NULL;
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (core->is_defined && !core->private_abi && core->jit_offset < g_cf.jit_len &&
            strcmp(core->name, name) == 0)
            return g_cf.jit_buf + core->jit_offset;
    }
    return NULL;
}

static void check_lowering(int argc, char **argv) {
    CfCheckedError error;
    cf_reset_ir();
    g_cf.target_arch = ARCH_ARM64;
    g_cf.target_os = HOST_OS;
    g_cf.cli_flags = CLI_VERILOG;
    assert(!cf_checked_lower_with_cleanup(&conditional, &scratch, &hook, &error));
    assert(!strcmp(error.message, "checked heap owners require hosted ARM64 lowering"));
    g_cf.cli_flags = 0;
    CfCheckedDropHook missing = hook;
    missing.allocate = NULL;
    assert(!cf_checked_lower_with_cleanup(&conditional, &scratch, &missing, &error));
    assert(!strcmp(error.message, "checked heap owners require an allocation hook"));
    assert(g_cf.core_count == 0 && g_cf.node_count == 0 && g_cf.label_count == 0);
    if (HOST_ARCH != ARCH_ARM64) return;

    assert(cf_fabric_init() == 0);
    register_hooks();
    int64_t start = cf_now_ns();
    assert(cf_checked_lower_with_cleanup(&conditional, &scratch, &hook, &error));
    assert(cf_checked_lower_with_cleanup(&replacement, &scratch, &hook, &error));
    assert(cf_checked_lower_with_cleanup(&slices, &scratch, &hook, &error));
    assert(cf_checked_lower_with_cleanup(&fields, &scratch, &hook, &error));
    assert(cf_checked_lower_with_cleanup(&strong, &scratch, &hook, &error));
    assert(cf_ir_validate("checked heap lowering"));
    assert(cf_codegen(start, start, cf_now_ns()) == 0);

    int64_t (*entry)(bool, bool, int64_t) = (int64_t (*)(bool, bool, int64_t))jit_fn(conditional.name);
    int64_t (*replace)(bool, bool, int64_t) = (int64_t (*)(bool, bool, int64_t))jit_fn(replacement.name);
    int64_t (*slice)(int64_t, int64_t, int64_t) = (int64_t (*)(int64_t, int64_t, int64_t))jit_fn(slices.name);
    int64_t (*field)(bool, int64_t) = (int64_t (*)(bool, int64_t))jit_fn(fields.name);
    int64_t (*strong_cell)(bool, int64_t) = (int64_t (*)(bool, int64_t))jit_fn(strong.name);
    assert(entry && replace && slice && field && strong_cell);
    if (argc == 2) {
        struct rlimit no_core = {0, 0};
        assert(setrlimit(RLIMIT_CORE, &no_core) == 0);
        int64_t index = !strcmp(argv[1], "--negative-index") ? -1 : 4;
        (void)slice(index, 2, 4);
        abort();
    }
    for (unsigned move = 0; move < 2; move++) {
        reset_trace(0);
        assert(field(move, 42) == 42 && trace.releases == 2 + move);
        assert(trace.released_places == ((UINT64_C(1) << B_LEFT) | (UINT64_C(1) << B_RIGHT) |
                                         ((uint64_t)move << EXTRA)));
    }
    reset_trace(3);
    assert(field(true, 23) == 23 && trace.releases == 2);
    assert(trace.released_places == ((UINT64_C(1) << EXTRA) | (UINT64_C(1) << A_RIGHT)));
    reset_trace(2);
    assert(field(true, 23) == -1 && trace.releases == 1 && trace.last_place == A_LEFT);
    for (unsigned move = 0; move < 2; move++) {
        for (unsigned early = 0; early < 2; early++) {
            reset_trace(0);
            assert(entry(move, early, 42) == 42);
            assert(trace.attempts == 1 && trace.releases == 1 && !trace.live);
            assert(trace.last_place == (move ? MOVED : OWNER) && trace.last_value == 42);
        }
    }
    reset_trace(1);
    assert(entry(true, true, 42) == -1);
    assert(trace.attempts == 1 && trace.releases == 0 && !trace.live);

    reset_trace(0);
    assert(replace(false, false, 42) == 0);
    assert(trace.attempts == 2 && trace.releases == 2 && !trace.live && trace.last_value == 0);
    reset_trace(1);
    assert(replace(false, false, 42) == -1);
    assert(trace.attempts == 1 && trace.releases == 0 && !trace.live);
    reset_trace(2);
    assert(replace(false, false, 42) == -1);
    assert(trace.attempts == 2 && trace.releases == 1 && !trace.live && trace.last_value == 42);
    reset_trace(0);
    assert(slice(0, 2, 4) == 42 && trace.releases == 1);
    reset_trace(0);
    assert(slice(3, 2, 4) == 0 && trace.releases == 1);
    reset_trace(2);
    assert(slice(1, 2, 1) == 0 && trace.releases == 1 && trace.attempts == 2);
    reset_trace(0);
    assert(slice(0, INT64_MAX, 1) == -1 && trace.attempts == 0 && trace.releases == 0);
    assert(slice(0, 0, 1) == -1 && trace.attempts == 0);
    assert(slice(0, -1, 1) == -1 && trace.attempts == 0);

    for (unsigned keep = 0; keep < 2; keep++) {
        reset_trace(0);
        assert(strong_cell(keep, INT64_MIN) == (keep ? INT64_MIN : -1));
        assert(trace.attempts == 1 && trace.releases == 1);
        assert(trace.last_place == (keep ? MOVED_REF : STRONG) && trace.last_value == INT64_MIN);
    }
    reset_trace(1);
    assert(strong_cell(true, 42) == -1);
    assert(trace.attempts == 1 && trace.releases == 0);
    reset_trace(0);
}

int main(int argc, char **argv) {
    check_fields();
    check_ownership();
    check_replacement();
    check_slices();
    CfCheckedError error;
    assert(cf_checked_verify(&strong, &scratch, &error));
    check_lowering(argc, argv);
    return 0;
}
