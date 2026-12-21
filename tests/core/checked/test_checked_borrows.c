#include "checked.h"
#include "cfabric.h"

#include <assert.h>
#include <inttypes.h>
#include <string.h>

enum { CHOICE, X, Y, RESULT, SHARED, ALIAS, EXCLUSIVE, MOVED };

#define COUNT(array) (sizeof(array) / sizeof((array)[0]))
#define CONST(line, dest, value) {{line, 1}, CF_CHECKED_CONST, dest, {.constant = value}}
#define FROM(line, op, dest, place) {{line, 1}, op, dest, {.source = place}}
#define BORROW(line, dest, source, loan_id) {{line, 1}, CF_CHECKED_BORROW, dest, {.borrow = {source, loan_id}}}
#define END(line, loan_id) {{line, 1}, CF_CHECKED_END_LOAN, WIRE_NONE, {.loan = loan_id}}
#define JUMP(line, target) {{line, 1}, CF_CHECKED_GOTO, 0, target, 0, 0}
#define BRANCH(line, yes, no) {{line, 1}, CF_CHECKED_BRANCH, CHOICE, yes, no, 0}
#define RETURN(line, place) {{line, 1}, CF_CHECKED_RETURN, place, 0, 0, 0}

static const CfCheckedPlace places[] = {
    {CF_STR_LIT("choice"), CF_CHECKED_BOOL},
    {CF_STR_LIT("x"), CF_CHECKED_I64},
    {CF_STR_LIT("y"), CF_CHECKED_I64},
    {CF_STR_LIT("result"), CF_CHECKED_I64},
    {CF_STR_LIT("shared"), CF_CHECKED_SHARED_I64},
    {CF_STR_LIT("alias"), CF_CHECKED_SHARED_I64},
    {CF_STR_LIT("exclusive"), CF_CHECKED_EXCLUSIVE_I64},
    {CF_STR_LIT("moved"), CF_CHECKED_EXCLUSIVE_I64},
};
static CfCheckedScratch scratch;

static const CfCheckedOp straight_ops[] = {
    CONST(1, X, 19),
    CONST(2, Y, 23),
    BORROW(3, SHARED, X, 0),
    FROM(4, CF_CHECKED_COPY, ALIAS, SHARED),
    BORROW(5, SHARED, Y, 1),
    FROM(6, CF_CHECKED_LOAD, RESULT, ALIAS),
    END(7, 0),
    END(8, 1),
    BORROW(9, EXCLUSIVE, Y, 2),
    FROM(10, CF_CHECKED_MOVE, MOVED, EXCLUSIVE),
    FROM(11, CF_CHECKED_STORE, MOVED, RESULT),
    FROM(12, CF_CHECKED_LOAD, X, MOVED),
    END(13, 2),
    CONST(14, X, 42),
    {{15, 1}, CF_CHECKED_STORAGE_DEAD, X, {0}},
};
static const CfCheckedBlock straight_block = {0, COUNT(straight_ops), RETURN(16, Y)};
static const CfCheckedFunction straight = {
    .name = "checked_straight", .places = places, .blocks = &straight_block, .ops = straight_ops,
    .place_count = COUNT(places), .param_count = 1, .block_count = 1, .op_count = COUNT(straight_ops),
    .result = CF_CHECKED_I64, .loan_count = 3,
};

static const CfCheckedOp join_ops[] = {
    CONST(1, X, 19),
    CONST(2, Y, 23),
    BORROW(4, SHARED, X, 0),
    BORROW(5, SHARED, Y, 1),
    FROM(6, CF_CHECKED_LOAD, RESULT, SHARED),
    END(7, 0),
    END(8, 1),
};
static const CfCheckedBlock join_blocks[] = {
    {0, 2, BRANCH(3, 1, 2)},
    {2, 1, JUMP(4, 3)},
    {3, 1, JUMP(5, 3)},
    {4, 3, RETURN(9, RESULT)},
};
static const CfCheckedFunction joined = {
    .name = "checked_borrow_join", .places = places, .blocks = join_blocks, .ops = join_ops,
    .place_count = COUNT(places), .param_count = 1, .block_count = COUNT(join_blocks),
    .op_count = COUNT(join_ops), .result = CF_CHECKED_I64, .loan_count = 2,
};

static const CfCheckedOp loop_ops[] = {
    CONST(1, X, 19),
    CONST(2, Y, 23),
    FROM(3, CF_CHECKED_COPY, RESULT, X),
    BORROW(5, EXCLUSIVE, X, 0),
    FROM(6, CF_CHECKED_STORE, EXCLUSIVE, Y),
    END(7, 0),
    CONST(8, CHOICE, 0),
};
static const CfCheckedBlock loop_blocks[] = {
    {0, 2, JUMP(2, 1)},
    {2, 1, BRANCH(4, 2, 3)},
    {3, 4, JUMP(8, 1)},
    {7, 0, RETURN(9, RESULT)},
};
static const CfCheckedFunction loop = {
    .name = "checked_borrow_loop", .places = places, .blocks = loop_blocks, .ops = loop_ops,
    .place_count = COUNT(places), .param_count = 1, .block_count = COUNT(loop_blocks),
    .op_count = COUNT(loop_ops), .result = CF_CHECKED_I64, .loan_count = 1,
};

static void reject(const CfCheckedFunction *fn, const char *message, uint32_t line, uint32_t origin) {
    CfCheckedError error;
    assert(!cf_checked_verify(fn, &scratch, &error));
    assert(!strcmp(error.message, message));
    assert(error.span.line == line && error.loan_span.line == origin);
}

static void check_straight_line(void) {
    const char *conflict = "access conflicts with an active loan";
    const char *expired = "use of a reference after its loan ended";
    CfCheckedOp ops[COUNT(straight_ops)];
    memcpy(ops, straight_ops, sizeof(ops));
    CfCheckedBlock body = straight_block;
    CfCheckedFunction fn = straight;
    fn.ops = ops;
    fn.blocks = &body;
    assert(cf_checked_verify(&fn, &scratch, NULL));

    ops[5] = (CfCheckedOp)CONST(6, X, 42);
    reject(&fn, conflict, 6, 3); /* Rebinding SHARED to y leaves ALIAS's loan of x active. */
    ops[5] = (CfCheckedOp)FROM(6, CF_CHECKED_MOVE, RESULT, X);
    reject(&fn, conflict, 6, 3);
    ops[5] = (CfCheckedOp)FROM(6, CF_CHECKED_STORE, SHARED, X);
    reject(&fn, "cannot write through a shared reference", 6, 0);
    ops[5] = (CfCheckedOp){{6, 1}, CF_CHECKED_STORAGE_DEAD, X, {0}};
    reject(&fn, conflict, 6, 3);
    ops[5] = straight_ops[5];

    ops[0].dest = RESULT;
    reject(&fn, "read of possibly uninitialized place", 3, 0);
    ops[0] = straight_ops[0];
    ops[3] = (CfCheckedOp)CONST(4, ALIAS, 0);
    reject(&fn, "cannot construct a reference from a constant", 4, 0);
    ops[3] = straight_ops[3];

    ops[9].opcode = CF_CHECKED_COPY;
    reject(&fn, "cannot copy an exclusive reference", 10, 0);
    ops[9] = straight_ops[9];
    ops[10].dest = EXCLUSIVE;
    reject(&fn, "read of possibly moved-from place", 11, 0);
    ops[10] = straight_ops[10];
    ops[11] = (CfCheckedOp)FROM(12, CF_CHECKED_COPY, X, Y);
    reject(&fn, conflict, 12, 9);
    ops[11] = straight_ops[11];
    ops[13] = (CfCheckedOp)FROM(14, CF_CHECKED_LOAD, RESULT, ALIAS);
    reject(&fn, expired, 14, 3);
    ops[13] = straight_ops[13];

    /* Ending storage does not let a later write initialize it implicitly. */
    ops[13] = straight_ops[14];
    ops[14] = straight_ops[13];
    reject(&fn, "access to storage outside its lifetime", 14, 0);
    ops[14] = (CfCheckedOp){{15, 1}, CF_CHECKED_STORAGE_LIVE, X, {0}};
    assert(cf_checked_verify(&fn, &scratch, NULL));
    body.term.value = X;
    reject(&fn, "read of possibly uninitialized place", 16, 0);
    body.term.value = MOVED;
    reject(&fn, "cannot return a local reference", 16, 0);
}

static void check_join(void) {
    CfCheckedOp ops[COUNT(join_ops)];
    memcpy(ops, join_ops, sizeof(ops));
    CfCheckedFunction fn = joined;
    fn.ops = ops;
    assert(cf_checked_verify(&fn, &scratch, NULL));

    ops[4] = (CfCheckedOp)CONST(6, X, 42);
    reject(&fn, "access conflicts with an active loan", 6, 4);
    ops[4] = (CfCheckedOp)END(6, 0);
    ops[5] = join_ops[4];
    reject(&fn, "use of a reference after its loan ended", 6, 4);
}

static void check_back_edges(void) {
    CfCheckedOp ops[COUNT(loop_ops)];
    memcpy(ops, loop_ops, sizeof(ops));
    CfCheckedFunction fn = loop;
    fn.ops = ops;
    assert(cf_checked_verify(&fn, &scratch, NULL));
    ops[5] = (CfCheckedOp)CONST(7, RESULT, 42);
    reject(&fn, "access conflicts with an active loan", 3, 5);
    fn.infer_loan_ends = true;
    assert(cf_checked_verify(&fn, &scratch, NULL));
    fn.infer_loan_ends = false;

    CfCheckedOp stale_ops[] = {
        CONST(1, X, 19),
        BORROW(2, SHARED, X, 0),
        FROM(3, CF_CHECKED_COPY, ALIAS, SHARED),
        BORROW(4, SHARED, X, 1),
        FROM(5, CF_CHECKED_LOAD, RESULT, ALIAS),
        FROM(6, CF_CHECKED_COPY, ALIAS, SHARED),
        END(7, 1),
    };
    const CfCheckedBlock stale_blocks[] = {
        {0, 3, JUMP(3, 1)},
        {3, 2, BRANCH(5, 2, 3)},
        {5, 2, JUMP(7, 1)},
        {7, 0, RETURN(8, RESULT)},
    };
    fn.ops = stale_ops;
    fn.blocks = stale_blocks;
    fn.op_count = COUNT(stale_ops);
    fn.loan_count = 2;
    reject(&fn, "use of a reference after its loan ended", 5, 4);
    fn.infer_loan_ends = true;
    reject(&fn, "use of a reference after its loan ended", 5, 4);
    stale_ops[6] = (CfCheckedOp)CONST(7, RESULT, 42);
    reject(&fn, "borrow site already has an active loan", 4, 4);
}

static const CfCheckedPlace bool_places[] = {
    {CF_STR_LIT("input"), CF_CHECKED_BOOL},
    {CF_STR_LIT("ref"), CF_CHECKED_EXCLUSIVE_BOOL},
    {CF_STR_LIT("result"), CF_CHECKED_BOOL},
};
static const CfCheckedOp bool_ops[] = {
    BORROW(1, 1, 0, 0),
    FROM(2, CF_CHECKED_LOAD, 2, 1),
    END(3, 0),
};
static const CfCheckedBlock bool_block = {0, COUNT(bool_ops), RETURN(4, 2)};
static const CfCheckedFunction bool_argument = {
    .name = "checked_bool_argument", .places = bool_places, .blocks = &bool_block, .ops = bool_ops,
    .place_count = COUNT(bool_places), .param_count = 1, .block_count = 1, .op_count = COUNT(bool_ops),
    .result = CF_CHECKED_BOOL, .loan_count = 1,
};

static const CfCheckedPlace helper_places[] = {
    {CF_STR_LIT("input"), CF_CHECKED_SHARED_I64},
    {CF_STR_LIT("local"), CF_CHECKED_I64},
    {CF_STR_LIT("ref"), CF_CHECKED_SHARED_I64},
};
static const CfCheckedBlock helper_block = {0, 0, RETURN(1, 0)};
static const CfCheckedFunction helper = {
    .name = "checked_reference_identity", .places = helper_places, .blocks = &helper_block,
    .place_count = COUNT(helper_places), .param_count = 1, .block_count = 1,
    .result = CF_CHECKED_SHARED_I64,
};

static void check_call_result(const CfCheckedFunction *caller) {
    CfCheckedOp local_ops[] = {CONST(1, 1, 9), BORROW(2, 2, 1, 0)};
    CfCheckedBlock local_block = {0, COUNT(local_ops), RETURN(3, 2)};
    CfCheckedFunction bad = helper;
    bad.ops = local_ops;
    bad.blocks = &local_block;
    bad.op_count = COUNT(local_ops);
    bad.loan_count = 1;
    reject(&bad, "returned borrow must come from the reference parameter", 3, 2);

    CfCheckedOp caller_ops[5];
    memcpy(caller_ops, caller->ops, sizeof(caller_ops));
    caller_ops[3] = (CfCheckedOp)CONST(4, X, 17);
    bad = *caller;
    bad.ops = caller_ops;
    reject(&bad, "access conflicts with an active loan", 4, 2);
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

static void check_lowering(void) {
    CfCheckedError error;
    cf_reset_ir();
    g_cf.target_arch = ARCH_ARM64;
    g_cf.target_os = HOST_OS;
    g_cf.cli_flags = CLI_VERILOG;
    assert(!cf_checked_lower(&straight, &scratch, &error));
    assert(!strcmp(error.message, "checked references require hosted ARM64 lowering"));
    g_cf.target_arch = ARCH_X64;
    g_cf.cli_flags = 0;
    assert(!cf_checked_lower(&straight, &scratch, &error));
    assert(g_cf.core_count == 0 && g_cf.node_count == 0 && g_cf.label_count == 0);

    if (HOST_ARCH != ARCH_ARM64) return;
    g_cf.target_arch = HOST_ARCH;
    assert(cf_fabric_init() == 0);
    int64_t start = cf_now_ns();
    assert(cf_checked_lower(&straight, &scratch, &error));
    assert(cf_checked_lower(&joined, &scratch, &error));
    assert(cf_checked_lower(&loop, &scratch, &error));
    assert(cf_checked_lower(&bool_argument, &scratch, &error));
    uint16_t callee = (uint16_t)g_cf.core_count;
    assert(cf_checked_lower(&helper, &scratch, &error));
    const CfCheckedOp caller_ops[] = {
        CONST(1, X, 42),
        BORROW(2, SHARED, X, 0),
        {{3, 1}, CF_CHECKED_CALL_BORROW, ALIAS, {.call = {SHARED, callee}}},
        FROM(4, CF_CHECKED_LOAD, RESULT, ALIAS),
        END(5, 0),
    };
    const CfCheckedBlock caller_block = {0, COUNT(caller_ops), RETURN(6, RESULT)};
    const CfCheckedFunction caller = {
        .name = "checked_run_borrowed_call", .places = places, .blocks = &caller_block, .ops = caller_ops,
        .place_count = COUNT(places), .param_count = 1, .block_count = 1, .op_count = COUNT(caller_ops),
        .loan_count = 1, .result = CF_CHECKED_I64,
    };
    check_call_result(&caller);
    assert(cf_checked_lower(&caller, &scratch, &error));
    assert(cf_ir_validate("checked borrow lowering"));
    assert(cf_codegen(start, start, cf_now_ns()) == 0);
    unsigned branches = 0, loads = 0, stores = 0;
    for (uint32_t i = 0; i < g_cf.node_count; i++) {
        const Node *node = &g_cf.nodes[i];
        if (node->flags & FLAG_DEAD) continue;
        branches += node->op == OP_BRZ || node->op == OP_BRNZ || node->op == OP_BR_CMP ||
                    node->op == OP_BR_CMP_IMM || node->op == OP_BR_FCMP;
        loads += node->op == OP_MEM_LD;
        stores += node->op == OP_MEM_ST;
    }
    assert(branches == 2 && loads && stores); /* Only the fixture branches, with no null guards. */
    long long (*single)(bool) = (long long (*)(bool))jit_fn(straight.name);
    long long (*select)(bool) = (long long (*)(bool))jit_fn(joined.name);
    long long (*iterate)(bool) = (long long (*)(bool))jit_fn(loop.name);
    bool (*flag)(bool) = (bool (*)(bool))jit_fn(bool_argument.name);
    long long (*call)(bool) = (long long (*)(bool))jit_fn(caller.name);
    assert(single && single(false) == 19);
    assert(select && select(true) == 19 && select(false) == 23);
    assert(iterate && iterate(true) == 23 && iterate(false) == 19);
    assert(flag && flag(true) && !flag(false));
    assert(call && call(false) == 42);
}

static int measure(bool legacy) {
    static const char source[] =
        "long long checked_borrow_join(_Bool choice) {"
        "long long x = 19, y = 23; const long long *p;"
        "if (choice) p = &x; else p = &y; return *p; }";
    if (HOST_ARCH != ARCH_ARM64) return 2;
    g_cf.target_arch = HOST_ARCH;
    g_cf.target_os = HOST_OS;
    if (cf_fabric_init() != 0) return 2;
    int64_t start = cf_now_ns();
    if (legacy) {
        if (cf_compile(source) != 0) return 2;
    } else {
        cf_reset_ir();
        if (!cf_checked_lower(&joined, &scratch, NULL) || cf_codegen(start, start, cf_now_ns()) != 0)
            return 2;
    }
    int64_t compiled = cf_now_ns();
    long long (*entry)(bool) = (long long (*)(bool))(legacy ? cf_get_fn(joined.name) : jit_fn(joined.name));
    if (!entry) return 2;
    int64_t begin = cf_now_ns(), total = 0;
    for (unsigned i = 0; i < 10000000; i++) total += entry((i & 1u) != 0);
    int64_t elapsed = cf_now_ns() - begin;
    if (total != INT64_C(210000000)) return 2;
    int64_t verify_ns = 0;
    if (!legacy) {
        begin = cf_now_ns();
        for (unsigned i = 0; i < 100000; i++)
            if (!cf_checked_verify(&joined, &scratch, NULL)) return 2;
        verify_ns = (cf_now_ns() - begin) / 100000;
    }
    printf("%" PRId64 " %" PRId64 " %u %zu %" PRId64 "\n", compiled - start, elapsed,
           g_cf.jit_len, legacy ? 0 : sizeof(scratch), verify_ns);
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1) {
        if (strcmp(argv[1], "--measure") || argc > 3 || (argc == 3 && strcmp(argv[2], "--legacy"))) return 2;
        return measure(argc == 3);
    }
    check_straight_line();
    check_join();
    check_back_edges();
    check_lowering();
    return 0;
}
