/* Ruby subset -> CFabric netlist. Parse once, discover method specializations,
 * then emit one native core per reachable signature. Blocks are inlined. */
#include "cf_str.h"
#include "cfabric_ir.h"
#include "diag.h"
#include "frontend/frontend.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#define IS(s, literal) cf_str_eq((s), CF_STR_LIT(literal))
#define error_at(x, ...) cf_micro_diag_error_at((x)->line, (x)->col, __VA_ARGS__)

enum {
    /* AUDIT[ORANGE] RUBY-12 (source): fixed static AST/depth/args/methods/types/fields caps */
    MAX_AST = 16384,
    MAX_DEPTH = 96,
    MAX_ARGS = 4,
    MAX_VALUES = 16,
    MAX_METHODS = 256,
    MAX_TYPES = 128,
    MAX_FIELDS = 32
};

#include "parse.inc"

/* A type is a scalar kind or an index into the array/class/hash layouts. */
enum { UNKNOWN, DEAD, NIL, BOOL, INT, FLOAT, STR, SYM, FIRST_LAYOUT };
typedef struct {
    CfStr name;
    int type, slot;
} Local;
typedef struct {
    CfStr name;
    int type, key_tag;
} Field;
typedef struct {
    int kind, element, count;
    Expr *origin;
    Field fields[MAX_FIELDS];
} Layout;
typedef struct {
    Expr *def;
    int id, owner, count, types[MAX_ARGS], result;
} Method;
typedef struct {
    IPCore *core; /* NULL during discovery */
    Method *method;
    Expr *at;
    Local locals[MAX_LOCALS];
    int count, depth, stop, again, failed, initialized;
    uint16_t context;
    bool mapping, iterator_value;
} Lower;
typedef struct {
    int type;
    uint16_t w;
} Value;

static struct {
    Layout layouts[MAX_TYPES];
    Method methods[MAX_METHODS];
    int types, count, depth;
    bool context, heap;
    Expr *root, *current;
} unit;

#define fail(...) error_at(l->at, __VA_ARGS__)
static Value lower_expr(Lower *l, Expr *x);
static Value body(Lower *l, Expr *x, bool wanted);
static void lower_method(Method *method, IPCore *core);
static Value value(int type, uint16_t w) {
    return (Value){type, w};
}
static int kind(int type) {
    return type < FIRST_LAYOUT ? type : unit.layouts[type].kind;
}

#include "ir.inc"
#include "values.inc"
#include "methods.inc"
#include "lower.inc"

void ruby_compile_pipeline(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    cf_micro_diag_set_source("Ruby", path, source);
    cf_reset_ir();
    g_cf.str_used = 0;
    unit.root = parse(source);
    unit.current = NULL;
    unit.count = 1;
    unit.types = FIRST_LAYOUT;
    unit.depth = 0;
    unit.context = unit.heap = false;
    validate_declarations(unit.root);
    unit.methods[0] = (Method){.def = unit.root, .result = INT};
    lower_method(&unit.methods[0], NULL);
    int64_t parsed = cf_now_ns();

    for (int i = 0; i < unit.count; i++) {
        Method *m = &unit.methods[i];
        IPCore *core = &g_cf.cores[g_cf.core_count++];
        cf_reset_core(core);
        /* AUDIT[GREEN] RUBY-16 (source): clean two-pass specialization and hidden ABI lowering */
        if (i)
            snprintf(core->name, sizeof core->name, "__ruby_%d", i);
        else
            strcpy(core->name, "main");
        core->is_defined = true;
        core->is_static = i != 0;
        core->ret_type = i ? abi(m->result) : (CType){.base = TY_I32};
        int hidden = (i && unit.context) + (m->owner != 0);
        core->num_params = m->count + hidden;
        core->param_offset = cf_reserve_param_types(core->num_params);
        for (int j = 0; j < core->num_params; j++)
            g_cf.param_types[core->param_offset + j] = abi(j < hidden ? STR : m->types[j - hidden]);
    }
    g_cf.main_core_id = 0;
    for (int i = 0; i < unit.count; i++)
        lower_method(&unit.methods[i], &g_cf.cores[i]);
    cf_micro_diag_clear_source();
    cf_codegen(start, parsed, cf_now_ns());
    g_cf.diagnostic_file = NULL;
}
