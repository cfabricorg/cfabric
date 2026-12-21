#include "checked.h"
#include "cfabric.h"

#include <assert.h>
#include <inttypes.h>
#include <string.h>
#include <unistd.h>

enum { CHOICE, TRACE, OWNER_X, OWNER_Y, RESULT };

static const CfCheckedPlace places[] = {
    {CF_STR_LIT("choice"), CF_CHECKED_BOOL}, {CF_STR_LIT("trace"), CF_CHECKED_I64},
    {CF_STR_LIT("x"), CF_CHECKED_I64}, {CF_STR_LIT("y"), CF_CHECKED_I64},
    {CF_STR_LIT("result"), CF_CHECKED_I64},
};
static const uint16_t order[] = {OWNER_Y, OWNER_X};
static const CfCheckedBlock blocks[] = {
    {0, 2, {{3, 5}, CF_CHECKED_BRANCH, CHOICE, 1, 2, 0}},
    {2, 1, {{5, 5}, CF_CHECKED_GOTO, 0, 3, 0, 0}},
    {3, 0, {{7, 5}, CF_CHECKED_GOTO, 0, 3, 0, 0}},
    {3, 0, {{8, 5}, CF_CHECKED_RETURN, RESULT, 0, 0, 0}},
};
static const CfCheckedOp ops[] = {
    {{2, 5}, CF_CHECKED_CONST, RESULT, {.constant = 77}},
    {{2, 9}, CF_CHECKED_CONST, OWNER_X, {.constant = 19}},
    {{4, 9}, CF_CHECKED_MOVE, OWNER_Y, {.source = OWNER_X}},
};
static const CfCheckedFunction shared = {
    .name = "checked_cleanup", .places = places, .blocks = blocks, .ops = ops,
    .place_count = 5, .param_count = 2, .block_count = 4, .op_count = 3,
    .result = CF_CHECKED_I64, .drop_order = order, .drop_count = 2,
};
static CfCheckedScratch scratch;

/* Each release appends one byte containing the payload and place ID. The
 * trace is a native test word or a register attached to the Verilog bus. */
static void trace_drop(IPCore *core, uint16_t place, uint16_t value, void *context) {
    (void)core;
    (void)context;
    uint16_t addr = cf_ir_append(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, TRACE);
    uint16_t prev = cf_ir_append(OP_MEM_LD, FLAG_PURE, MEM_I64, addr, WIRE_NONE, WIRE_NONE, 0);
    uint16_t prefix = cf_ir_append(OP_SHL_IMM, FLAG_PURE, 8, prev, WIRE_NONE, WIRE_NONE, 0);
    uint16_t id = cf_ir_append(OP_ADD_IMM, FLAG_PURE, 0, value, WIRE_NONE, WIRE_NONE, place);
    uint16_t next = cf_ir_append(OP_OR, FLAG_PURE, 0, prefix, id, WIRE_NONE, 0);
    cf_ir_append(OP_MEM_ST, 0, MEM_I64, addr, WIRE_NONE, next, 0);
}

static const CfCheckedDropHook hook = {.emit = trace_drop, .max_nodes = 6};

static void verify_failure(const CfCheckedFunction *fn, const char *diagnostic) {
    CfCheckedError error;
    assert(!cf_checked_lower_with_cleanup(fn, &scratch, &hook, &error));
    assert(!strcmp(error.message, diagnostic));
    assert(g_cf.core_count == 0 && g_cf.node_count == 0 && g_cf.label_count == 0);
}

static void check_owners(void) {
    CfCheckedFunction fn = shared;
    CfCheckedOp body[4];
    memcpy(body, ops, sizeof(ops));
    fn.ops = body;

    body[2].opcode = CF_CHECKED_COPY;
    verify_failure(&fn, "owning places require a move between owners");
    body[2] = ops[2];
    body[2].dest = RESULT;
    verify_failure(&fn, "owning places require a move between owners");
    body[2] = ops[2];

    CfCheckedBlock exits[4];
    memcpy(exits, blocks, sizeof(blocks));
    fn.blocks = exits;
    exits[3].op_count = 1;
    body[3] = ops[1];
    fn.op_count = 4;
    verify_failure(&fn, "write would replace a possibly live owner");
    exits[3].op_count = 0;
    fn.op_count = 3;
    exits[3].term.value = OWNER_X;
    verify_failure(&fn, "cannot return a place scheduled for cleanup");
    exits[3].term.value = RESULT;

    const uint16_t duplicate[] = {OWNER_X, OWNER_X};
    fn.drop_order = duplicate;
    verify_failure(&fn, "invalid cleanup order");
    CfCheckedError error;
    assert(!cf_checked_lower(&shared, &scratch, &error));
    assert(!strcmp(error.message, "checked owners require a cleanup hook"));
    assert(cf_checked_verify(&shared, &scratch, &error));

    CfCheckedPlace large[MAX_LOCALS] = {0};
    memcpy(large, places, sizeof(places));
    fn = shared;
    fn.places = large;
    fn.place_count = MAX_LOCALS;
    verify_failure(&fn, "checked function exceeds netlist capacity");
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
    bool verilog = false, measure = false, direct = false, ordered = false, never = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--verilog")) verilog = true;
        else if (!strcmp(argv[i], "--measure")) measure = true;
        else if (!strcmp(argv[i], "--direct")) direct = true;
        else if (!strcmp(argv[i], "--ordered")) ordered = true;
        else if (!strcmp(argv[i], "--never")) never = true;
        else return 2;
    }

    g_cf.target_arch = HOST_ARCH;
    g_cf.target_os = HOST_OS;
    g_cf.cli_flags = verilog ? CLI_VERILOG : 0;
    if (cf_fabric_init() != 0) return 2;
    if (!verilog && !measure && !direct && !ordered && !never) check_owners();

    CfCheckedFunction fn = shared;
    CfCheckedBlock body[4];
    memcpy(body, blocks, sizeof(blocks));
    fn.blocks = body;
    CfCheckedOp straight[] = {ops[0], ops[1], {{2, 13}, CF_CHECKED_CONST, OWNER_Y, {.constant = 30}}};
    uint64_t expected[2] = {21, 22};
    unsigned flags = 2;
    if (direct) {
        body[1].term = body[3].term;
        body[2].term = body[3].term;
        fn.block_count = 3;
        flags = 0;
    } else if (ordered || never) {
        fn.ops = straight;
        fn.block_count = 1;
        fn.op_count = ordered ? 3 : 1;
        body[0] = (CfCheckedBlock){0, fn.op_count, body[3].term};
        expected[0] = expected[1] = ordered ? (UINT64_C(33) << 8) | 21 : 0;
        flags = 0;
    }

    int64_t start = cf_now_ns();
    CfCheckedError error;
    cf_reset_ir();
    if (!cf_checked_lower_with_cleanup(&fn, &scratch, &hook, &error)) {
        fprintf(stderr, "checked_cleanup:%u: %s\n", error.span.line, error.message);
        return 2;
    }
    assert(g_cf.cores[0].num_locals == fn.place_count + flags);
    if (!cf_ir_validate("cleanup lowering") || cf_codegen(start, start, cf_now_ns()) != 0) return 2;
    if (verilog) {
        cf_verilog_emit(STDOUT_FILENO);
        return 0;
    }

    int64_t compiled = cf_now_ns();
    long long (*entry)(bool, int64_t) = (long long (*)(bool, int64_t))jit_fn(fn.name);
    if (!entry) return 2;
    uint64_t trace;
    for (unsigned i = 0; i < 4; i++) {
        trace = 0;
        if (entry(i & 1, (intptr_t)&trace) != 77 || trace != expected[i & 1]) return 2;
    }
    if (measure) {
        const unsigned calls = 10000000;
        uint64_t total = 0;
        int64_t begin = cf_now_ns();
        for (unsigned i = 0; i < calls; i++) {
            trace = 0;
            long long value = entry(i & 1, (intptr_t)&trace);
            total += value + trace;
        }
        int64_t elapsed = cf_now_ns() - begin;
        if (total != calls * (UINT64_C(77) * 2 + expected[0] + expected[1]) / 2) return 2;
        const unsigned repeats = 100000;
        begin = cf_now_ns();
        for (unsigned i = 0; i < repeats; i++)
            if (!cf_checked_verify(&fn, &scratch, NULL)) return 2;
        int64_t verify_ns = (cf_now_ns() - begin) / repeats;
        printf("%" PRId64 " %" PRId64 " %u %zu %" PRId64 "\n", compiled - start, elapsed,
               g_cf.jit_len, sizeof(scratch), verify_ns);
    }
    return 0;
}
