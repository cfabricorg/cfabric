/* Lua/LuaJIT source -> CFabric netlist. Discover reachable specializations
 * with the same parser used for emission. No interpreter or tagged values. */
#include "cf_str.h"
#include "cfabric_ir.h"
#include "diag.h"
#include "frontend/frontend.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "lexer.inc"

enum { ARGS = 8, FUNCTIONS = 256, VARIABLES = 256, MAX_DEPTH = 96 };
typedef enum { UNKNOWN, NUM, BOOL, STR, NIL, INT, ARRAY, BIT_MODULE } Kind;
typedef struct {
    Kind k;
    uint16_t w;
    unsigned len;
} Value;
typedef struct {
    CfStr name;
    Kind k;
    unsigned slot, len;
    bool shared, global;
    unsigned limit; /* Proven index interval [1, limit], if nonzero. */
    unsigned iteration; /* One-based constant in a fully unrolled loop. */
    uint16_t index; /* Zero-based integer slot for this iteration. */
} Local;
typedef struct {
    CfStr name, params[ARGS];
    int count;
    Cursor body;
} Definition;
typedef struct {
    Definition *def;
    Kind types[ARGS], result;
    unsigned lengths[ARGS]; /* Array bounds are part of the specialization. */
    unsigned id, self_calls;
    bool branching, effects, memo, expand;
} Instance;
typedef struct {
    Cursor c;
    Instance *fn;
    IPCore *core; /* NULL while inferring */
    Local vars[VARIABLES];
    Local cache, key;
    unsigned scratch_end;
    int count, depth, blocks, break_to;
    bool expanding;
} Parser;
static struct {
    Definition defs[FUNCTIONS];
    Instance inst[FUNCTIONS];
    int ndefs, ninst, depth;
    /* Declaration locations assigned after initialization, across all
     * specializations. Overflow just disables induction variable reuse. */
    const char *assigned[VARIABLES];
    unsigned writes;
    /* Only the chunk can declare functions. A captured chunk binding
     * has a single cell, shared by every specialization that refers to it. */
    Local bindings[VARIABLES];
    int binding_count;
} unit;

static bool take(Parser *p, int t) {
    if (p->c.tok != t)
        return false;
    lex(&p->c);
    return true;
}
static void need(Parser *p, int t, const char *what) {
    if (!take(p, t))
        fail("expected %s", what);
}
static CfStr name(Parser *p) {
    CfStr s = p->c.text;
    need(p, NAME, "identifier");
    return s;
}
static Value val(Kind k, uint16_t w) { return (Value){k, w, 0}; }
static Value expr(Parser *p, int min);
static bool block(Parser *p);
static void lower(Instance *fn, IPCore *core);
static Value invoke(Parser *p, Definition *def, Value *args, int n);

#include "ir.inc"

#include "expr.inc"
#include "memo.inc"
#include "stmt.inc"

/* Expand a single level of a small two-return recursion. A fresh set
 * of parameter slots preserves simultaneous argument evaluation. */
static bool can_expand(Instance *f) {
    if (!f->branching || f->memo || f->effects || f->result != NUM ||
        g_cf.cli_no_opt || (g_cf.cli_flags & CLI_DENSITY) || CF_DEBUG ||
        !cf_bulk_mem_ok() || f->self_calls > 2)
        return false;
    for (int j = 0; j < f->def->count; j++)
        if (f->types[j] != NUM) return false;
    Cursor c = f->def->body;
    if (c.tok != IF) return false;
    const int pattern[] = {THEN, RETURN, END, RETURN, END};
    unsigned at = 0;
    for (int i = 0; i < 40; i++) {
        lex(&c);
        if (c.tok == pattern[at]) {
            if (++at == sizeof(pattern) / sizeof(*pattern)) return true;
        } else if (at == 1 || at == 3 || !c.tok || c.tok >= AND || c.tok == ';')
            return false;
    }
    return false;
}

static Value expand_call(Parser *p, Value *args) {
    Definition *d = p->fn->def;
    Parser nested = {.fn = p->fn, .core = p->core, .c = d->body, .expanding = true};
    Parser *q = &nested;
    for (int j = 0; j < d->count; j++) {
        Local *param = bind(q, d->params[j], args[j].k, args[j].len);
        write_local(q, param, args[j]);
    }
    Local result = {.k = NUM, .slot = slot(q, NUM)};
    int recurse = label(q), join = label(q);
    need(q, IF, "if");
    guard(q, recurse);
    need(q, THEN, "then");
    need(q, RETURN, "return");
    write_local(q, &result, expr(q, 1));
    jump(q, join);
    mark(q, recurse);
    need(q, END, "end");
    need(q, RETURN, "return");
    write_local(q, &result, expr(q, 1));
    mark(q, join);
    return read_local(q, &result);
}

/* Cache by concrete signature. Install before descending for recursion. */
static Value invoke(Parser *p, Definition *def, Value *args, int n) {
    if (n != def->count)
        fail("'%.*s' expects %d arguments", CF_STR_FMT(def->name), def->count);
    int i;
    for (i = 0; i < unit.ninst; i++) {
        Instance *f = &unit.inst[i];
        if (f->def != def)
            continue;
        int j = 0;
        while (j < n && f->types[j] == args[j].k && f->lengths[j] == args[j].len)
            j++;
        if (j == n)
            break;
    }
    if (i == unit.ninst) {
        if (p->core || i == FUNCTIONS || unit.depth >= 32)
            fail("function specialization limit reached");
        Instance *f = &unit.inst[unit.ninst++];
        *f = (Instance){.def = def, .id = i};
        for (int j = 0; j < n; j++) {
            f->lengths[j] = args[j].len;
            f->types[j] = args[j].k;
        }
        unit.depth++;
        lower(f, NULL);
        unit.depth--;
    }
    Instance *f = &unit.inst[i];
    if (!f->result)
        fail("recursive function needs a base return before recursion");
    if (!p->core) {
        if (p->fn == f)
            f->self_calls++;
        else
            p->fn->effects = true;
    } else if (p->fn == f && f->expand && !p->expanding) {
        return expand_call(p, args);
    } else if (f->memo) {
        Value actual[] = {args[0], memo_argument(p, f)};
        return call(p, OP_CORE_CALL, i, NUM, actual, 2, false);
    }
    return call(p, OP_CORE_CALL, i, f->result, args, n, false);
}

static void lower(Instance *fn, IPCore *core) {
    Definition *d = fn->def;
    Parser state = {.fn = fn, .core = core, .c = d->body, .break_to = -1};
    Parser *p = &state;
    if (core)
        core->start_node = g_cf.node_count;
    for (int i = 0; i < d->count; i++)
        bind(p, d->params[i], fn->types[i], fn->lengths[i]);
    if (core && !fn->id)
        allocate_captures(p);
    if (core && fn->memo)
        memo_enter(p);
    bool returns = block(p);
    if (fn->id) {
        need(p, END, "end");
        if (!returns && fn->result && fn->result != NIL)
            fail("function may also return nil");
        if (!fn->result)
            fn->result = NIL;
    } else {
        if (p->c.tok)
            fail("unexpected token '%.*s'", CF_STR_FMT(p->c.text));
    }
    if (!returns)
        node(p, OP_RET, 0, 0, integer(p, 0).w, WIRE_NONE, 0);
    if (core)
        core->end_node = g_cf.node_count;
}

void lua_compile_pipeline(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    cf_micro_diag_set_source("Lua", path, source);
    cf_reset_ir();
    g_cf.str_used = 0;
    /* Each appended entry is fully initialized. Avoid touching all 256
     * definition and specialization records for a one-function script. */
    unit.depth = unit.binding_count = unit.writes = 0;
    Cursor c = {.next = source, .line_start = source, .line = 1};
    if (*source == '#')
        while (*c.next && *c.next != '\n')
            c.next++;
    lex(&c);
    unit.ndefs = unit.ninst = 1;
    unit.defs[0] = (Definition){.body = c};
    unit.inst[0] = (Instance){.def = &unit.defs[0], .result = INT};
    lower(&unit.inst[0], NULL);
    int64_t parsed = cf_now_ns();
    for (int i = 0; i < unit.ninst; i++) {
        Instance *f = &unit.inst[i];
        IPCore *core = &g_cf.cores[g_cf.core_count++];
        cf_reset_core(core);
        if (i)
            snprintf(core->name, sizeof core->name, "__lua_%d_%.*s", i, CF_STR_FMT(f->def->name));
        else
            strcpy(core->name, "main");
        core->is_defined = true;
        core->is_static = i != 0;
        core->ret_type = i ? abi(f->result) : (CType){.base = TY_I32};
        f->memo = memo_candidate(f);
        f->expand = can_expand(f);
        core->num_params = f->def->count + f->memo;
        core->param_offset = cf_reserve_param_types(core->num_params);
        for (int j = 0; j < core->num_params; j++)
            g_cf.param_types[core->param_offset + j] = abi(j == f->def->count ? INT : f->types[j]);
    }
    g_cf.main_core_id = 0;
    for (int i = 0; i < unit.ninst; i++)
        lower(&unit.inst[i], &g_cf.cores[i]);
    cf_micro_diag_clear_source();
    cf_codegen(start, parsed, cf_now_ns());
    g_cf.diagnostic_file = NULL;
}
