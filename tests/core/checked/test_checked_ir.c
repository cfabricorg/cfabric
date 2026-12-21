#include "checked.h"
#include "cfabric.h"

#include <assert.h>
#include <inttypes.h>
#include <string.h>
#include <unistd.h>

enum { CHOICE, VALUE, RESULT };

static const CfCheckedPlace places[] = {
    {CF_STR_LIT("choice"), CF_CHECKED_BOOL}, {CF_STR_LIT("x"), CF_CHECKED_I64},
    {CF_STR_LIT("result"), CF_CHECKED_I64},
};
static const CfCheckedBlock blocks[] = {
    {0, 0, {{3, 5}, CF_CHECKED_BRANCH, CHOICE, 1, 2, 0}},
    {0, 1, {{4, 5}, CF_CHECKED_GOTO, 0, 3, 0, 0}},
    {1, 1, {{6, 5}, CF_CHECKED_GOTO, 0, 3, 0, 0}},
    {2, 1, {{8, 5}, CF_CHECKED_RETURN, RESULT, 0, 0, 0}},
};
static const CfCheckedOp ops[] = {
    {{4, 9}, CF_CHECKED_CONST, VALUE, {.constant = 23}},
    {{6, 9}, CF_CHECKED_CONST, VALUE, {.constant = 19}},
    {{8, 12}, CF_CHECKED_COPY, RESULT, {.source = VALUE}},
};
static const CfCheckedFunction join = {
    .name = "checked_join", .places = places, .blocks = blocks, .ops = ops,
    .place_count = 3, .param_count = 1, .block_count = 4, .op_count = 3,
    .result = CF_CHECKED_I64,
};
static const CfCheckedBlock move_blocks[] = {
    {0, 1, {{3, 5}, CF_CHECKED_BRANCH, CHOICE, 1, 2, 0}},
    {1, 2, {{5, 5}, CF_CHECKED_GOTO, 0, 3, 0, 0}},
    {3, 1, {{7, 5}, CF_CHECKED_GOTO, 0, 3, 0, 0}},
    {4, 0, {{8, 12}, CF_CHECKED_RETURN, VALUE, 0, 0, 0}},
};
static const CfCheckedOp move_ops[] = {
    {{2, 9}, CF_CHECKED_CONST, VALUE, {.constant = 23}},
    {{4, 13}, CF_CHECKED_MOVE, RESULT, {.source = VALUE}},
    {{5, 9}, CF_CHECKED_COPY, VALUE, {.source = RESULT}},
    {{7, 9}, CF_CHECKED_CONST, VALUE, {.constant = 19}},
};
static const char legacy[] =
    "long long checked_join(_Bool choice) {"
    "long long x; if (choice) x = 23; else x = 19; return x; }";
static CfCheckedScratch scratch;

static CfCheckedFunction without_write(unsigned arm, CfCheckedBlock *body, CfCheckedOp *operations) {
    memcpy(body, blocks, sizeof(blocks));
    operations[0] = ops[arm == 1];
    operations[1] = ops[2];
    body[arm].op_count = 0;
    for (unsigned b = arm + 1; b < join.block_count; b++) body[b].first_op--;
    CfCheckedFunction fn = join;
    fn.blocks = body;
    fn.ops = operations;
    fn.op_count--;
    return fn;
}

static CfCheckedFunction move_fixture(CfCheckedBlock *body, CfCheckedOp *operations,
                                      bool reinitialize, bool use_copy) {
    memcpy(body, move_blocks, sizeof(move_blocks));
    memcpy(operations, move_ops, sizeof(move_ops));
    CfCheckedFunction fn = join;
    fn.blocks = body;
    fn.ops = operations;
    fn.op_count = 4;
    if (!reinitialize) {
        operations[2] = operations[3];
        body[1].op_count--;
        body[2].first_op--;
        body[3].first_op--;
        fn.op_count--;
    }
    if (use_copy) operations[1].opcode = CF_CHECKED_COPY;
    return fn;
}

static void check_moves(void) {
    CfCheckedError error;
    CfCheckedBlock body[4];
    CfCheckedOp operations[4];
    CfCheckedFunction fn = move_fixture(body, operations, true, false);
    assert(cf_checked_verify(&fn, &scratch, &error));
    operations[1].dest = CHOICE;
    assert(!cf_checked_verify(&fn, &scratch, &error));
    assert(!strcmp(error.message, "invalid move operand"));
    operations[1].dest = VALUE;
    assert(!cf_checked_verify(&fn, &scratch, &error));
    assert(!strcmp(error.message, "cannot move a place to itself"));

    fn = move_fixture(body, operations, true, false);
    body[0] = (CfCheckedBlock){0, 2, {{6, 9}, CF_CHECKED_RETURN, RESULT, 0, 0, 0}};
    fn.block_count = 1;
    fn.op_count = 2;
    assert(cf_checked_verify(&fn, &scratch, &error));
    body[0].term.value = VALUE;
    assert(!cf_checked_verify(&fn, &scratch, &error));
    assert(error.move_span.line == 4 && error.move_span.column == 13);
    body[0].term.value = RESULT;
    operations[0] = move_ops[1];
    body[0].op_count = fn.op_count = 1;
    assert(!cf_checked_verify(&fn, &scratch, &error));
    assert(!strcmp(error.message, "read of possibly uninitialized place"));
    assert(error.span.line == 4 && error.move_span.line == 0);

    /* A move followed by a write must not explain an uninitialized read
     * caused by the other incoming edge. */
    fn = move_fixture(body, operations, true, false);
    body[0].op_count = 0;
    body[1].first_op = 0;
    body[1].op_count = 3;
    body[2].op_count = 0;
    body[3].first_op = fn.op_count = 3;
    assert(!cf_checked_verify(&fn, &scratch, &error));
    assert(!strcmp(error.message, "read of possibly uninitialized place"));
    assert(error.move_span.line == 0);

    /* The failing read precedes the move in its block. The back edge
     * carries the move from the previous iteration to the read. */
    const CfCheckedBlock loop[] = {
        {0, 1, {{2, 5}, CF_CHECKED_GOTO, 0, 1, 0, 0}},
        {1, 2, {{5, 5}, CF_CHECKED_BRANCH, CHOICE, 1, 2, 0}},
        {3, 0, {{8, 5}, CF_CHECKED_RETURN, RESULT, 0, 0, 0}},
    };
    operations[1] = (CfCheckedOp){{3, 12}, CF_CHECKED_COPY, RESULT, {.source = VALUE}};
    operations[2] = move_ops[1];
    fn.blocks = loop;
    fn.block_count = 3;
    assert(!cf_checked_verify(&fn, &scratch, &error));
    assert(error.span.line == 3 && error.move_span.line == 4);
    assert(cf_checked_verify(&join, &scratch, &error));
}

static void check_verifier(void) {
    CfCheckedError error;
    CfCheckedBlock body[4];
    CfCheckedOp operations[2];
    for (unsigned arm = 1; arm <= 2; arm++) {
        CfCheckedFunction fn = without_write(arm, body, operations);
        assert(!cf_checked_verify(&fn, &scratch, &error));
        assert(error.span.line == 8 && error.span.column == 12 && cf_str_eq(error.place, CF_STR_LIT("x")));
        body[arm].term.target = 0;
        assert(cf_checked_verify(&fn, &scratch, &error));
        assert(cf_checked_verify(&join, &scratch, &error));
    }

    CfCheckedFunction fn = without_write(2, body, operations);
    body[0].term.otherwise = 1; /* An unreachable block contributes no facts. */
    assert(cf_checked_verify(&fn, &scratch, &error));
    body[0].term.otherwise = 4;
    assert(!cf_checked_verify(&fn, &scratch, &error));
    assert(!strcmp(error.message, "invalid branch target"));
    body[0].term.otherwise = 1;
    body[0].term.value = VALUE;
    assert(!cf_checked_verify(&fn, &scratch, &error));
    assert(!strcmp(error.message, "branch requires a boolean place"));
    body[0].term.value = CHOICE;
    body[1].first_op = 1;
    assert(!cf_checked_verify(&fn, &scratch, &error));
    assert(!strcmp(error.message, "invalid block operation range"));

    CfCheckedBlock single = {0, 0, {{1, 4}, CF_CHECKED_RETURN, VALUE, 0, 0, 0}};
    fn = join;
    fn.blocks = &single;
    fn.block_count = 1;
    fn.op_count = 0;
    assert(!cf_checked_verify(&fn, &scratch, &error));
    assert(error.span.column == 4 && cf_str_eq(error.place, CF_STR_LIT("x")));
    fn.param_count = 2;
    assert(cf_checked_verify(&fn, &scratch, &error));

    const CfCheckedOp back_edge_write = {{5, 5}, CF_CHECKED_CONST, CHOICE, {.constant = 1}};
    const CfCheckedBlock loop[] = {
        {0, 0, {{2, 5}, CF_CHECKED_GOTO, 0, 1, 0, 0}},
        {0, 0, {{3, 5}, CF_CHECKED_BRANCH, CHOICE, 2, 3, 0}},
        {0, 1, {{6, 5}, CF_CHECKED_GOTO, 0, 1, 0, 0}},
        {1, 0, {{8, 5}, CF_CHECKED_RETURN, CHOICE, 0, 0, 0}},
    };
    fn = join;
    fn.blocks = loop;
    fn.ops = &back_edge_write;
    fn.op_count = 1;
    fn.param_count = 0;
    fn.result = CF_CHECKED_BOOL;
    assert(!cf_checked_verify(&fn, &scratch, &error));
    assert(error.span.line == 3 && cf_str_eq(error.place, CF_STR_LIT("choice")));
    fn.param_count = 1;
    assert(cf_checked_verify(&fn, &scratch, &error));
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

int main(int argc, char **argv) {
    bool verilog = false, reject_join = false, bench = false, baseline = false;
    bool move = false, use_copy = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--verilog")) verilog = true;
        else if (!strcmp(argv[i], "--reject")) reject_join = true;
        else if (!strcmp(argv[i], "--measure")) bench = true;
        else if (!strcmp(argv[i], "--legacy")) baseline = true;
        else if (!strcmp(argv[i], "--move")) move = true;
        else if (!strcmp(argv[i], "--move-copy")) move = use_copy = true;
        else return 2;
    }
    if (baseline && move) return 2;
    if (!bench && !verilog && !reject_join) {
        check_verifier();
        check_moves();
    }

    g_cf.target_arch = HOST_ARCH;
    g_cf.target_os = HOST_OS;
    g_cf.cli_flags = verilog ? CLI_VERILOG : 0;
    if (cf_fabric_init() != 0) return 2;

    CfCheckedBlock body[4];
    CfCheckedOp operations[4];
    CfCheckedFunction fn = join;
    int64_t start = cf_now_ns();
    if (baseline) {
        if (cf_compile(legacy) != 0) {
            fprintf(stderr, "%s\n", cf_last_error());
            return 2;
        }
    } else {
        if (move) fn = move_fixture(body, operations, !reject_join, use_copy);
        else if (reject_join) fn = without_write(2, body, operations);
        CfCheckedError error;
        cf_reset_ir();
        if (!cf_checked_lower(&fn, &scratch, &error)) {
            assert(g_cf.core_count == 0 && g_cf.node_count == 0 && g_cf.label_count == 0);
            fprintf(stderr, "checked_join:%u:%u: %s '%.*s'\n", error.span.line, error.span.column,
                    error.message, CF_STR_FMT(error.place.len ? error.place : CF_STR_LIT("?")));
            if (error.move_span.line)
                fprintf(stderr, "checked_join:%u:%u: '%.*s' moved here\n",
                        error.move_span.line, error.move_span.column, CF_STR_FMT(error.place));
            return 1;
        }
        if (reject_join) return 2;
        if (!cf_ir_validate("checked lowering")) return 2;
        if (cf_codegen(start, start, cf_now_ns()) != 0) return 2;
    }
    if (verilog) {
        cf_verilog_emit(STDOUT_FILENO);
        return 0;
    }

    int64_t compiled = cf_now_ns();
    long long (*entry)(bool) = (long long (*)(bool))(baseline ? cf_get_fn(join.name) : jit_fn(join.name));
    if (!entry || entry(false) != 19 || entry(true) != 23) return 2;
    if (bench) {
        int64_t begin = cf_now_ns();
        int64_t total = 0;
        for (unsigned i = 0; i < 10000000; i++) total += entry((i & 1u) != 0);
        int64_t elapsed = cf_now_ns() - begin;
        if (total != INT64_C(210000000)) return 2;
        int64_t verify_ns = 0;
        if (!baseline) {
            const unsigned repeats = 100000;
            begin = cf_now_ns();
            for (unsigned i = 0; i < repeats; i++)
                if (!cf_checked_verify(&fn, &scratch, NULL)) return 2;
            verify_ns = (cf_now_ns() - begin) / repeats;
        }
        printf("%" PRId64 " %" PRId64 " %u %zu %" PRId64 "\n", compiled - start, elapsed,
               g_cf.jit_len, baseline ? 0 : sizeof(scratch), verify_ns);
    }
    return 0;
}
