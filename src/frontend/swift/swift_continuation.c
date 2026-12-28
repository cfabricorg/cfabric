#include "swift_internal.h"

/* A Darwin continuation is a shared arena record. The registration runs
 * inline, then the calling thread waits on a counting semaphore. Signaling
 * before registration returns is valid. Copies share the one-shot check. */
enum { STATE = 8, SEMAPHORE = 16, RESULT = 24 }; /* lock at offset zero */
enum { RETURNED = 1, CANCELLED = 2 };

static int word(SwiftParser *p, const char *name) {
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, name)) return 0;
    sw_next(&p->lex);
    return 1;
}

static void expect(SwiftParser *p, const char *name) {
    if (!word(p, name)) sw_die(p->lex.t.line, "expected '%s'", name);
}

int sw_async_handle_type(SwiftParser *p, SwTKind kind, int line) {
    sw_expect_sym(p, "<");
    int result = word(p, "Void") ? sw_type_intern(p, SW_T_UNIT, 0, 0) : sw_parse_type(p);
    if (sw_type_has_param(p, result) || (kind == SW_T_CONTINUATION && sw_type_nvals(p, result) >= SW_MAX_WIRES))
        sw_die(line, "unsupported async result type");
    sw_expect_sym(p, ",");
    int throwing = !word(p, "Never");
    if (throwing) {
        (void)word(p, "any");
        expect(p, "Error");
    }
    sw_expect_sym(p, ">");
    return sw_type_intern(p, kind, throwing, result);
}

static uint16_t load_word(uint16_t base, int offset) {
    return sw_node(OP_MEM_LD, 0, sw_mem_aux_i64() | MEM_AUX_VOLATILE, base,
                   WIRE_NONE, WIRE_NONE, offset);
}

static void store_word(uint16_t base, int offset, uint16_t value) {
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64() | MEM_AUX_VOLATILE, base, WIRE_NONE, value, offset);
}

/* Both inline closures catch propagated errors at their own boundary. */
static SwVal inline_result(SwiftParser *p, int snapshot, int line) {
    (void)word(p, "return");
    int failure = -1, mode = p->try_mode;
    int *outer = p->task_failure;
    unsigned previous_status = p->task_status;
    p->task_failure = &failure;
    p->try_mode = 0;
    int awaiting = p->awaiting;
    p->awaiting = 0;
    SwVal result = sw_expr(p, 1);
    p->awaiting = awaiting;
    p->try_mode = mode;
    unsigned status = p->task_status;
    p->task_status = previous_status;
    p->task_failure = outer;
    (void)sw_accept_sym(p, ";");
    sw_expect_sym(p, "}");
    if ((snapshot || failure >= 0) && result.type == SW_TYPE_VOID)
        result = (SwVal){.type = sw_type_intern(p, SW_T_UNIT, 0, 0), .n = 1, .w = {sw_const(0)}};
    if (snapshot) {
        if (result.type < 0 || result.n >= SW_MAX_WIRES || result.is_borrow ||
            result.n != sw_type_nvals(p, result.type))
            sw_die(line, "unsupported task result");
        result = sw_copy_aggregate_field(p, result, result.type, line);
    }
    if (failure >= 0) {
        /* Join success and cancellation before restoring the binding.
         * Propagation then targets the enclosing scope's cleanup. */
        if (result.type < 0 || result.n >= SW_MAX_WIRES)
            sw_die(line, "invalid throwing closure result");
        unsigned slots[SW_MAX_WIRES] = {0};
        uint32_t done = cf_new_label(line);
        for (int i = 0; i <= result.n; i++) {
            slots[i] = sw_new_slot(p->core);
            sw_write_slot(slots[i], i ? result.w[i-1] : sw_const(1));
        }
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, failure);
        sw_write_slot(slots[0], sw_read_slot(status));
        for (int i = 1; i <= result.n; i++) sw_write_slot(slots[i], sw_const(0));
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        result.type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, result.type);
        result.n++;
        for (int i = 0; i < result.n; i++) result.w[i] = sw_read_slot(slots[i]);
    }
    return result;
}

static void inline_void_body(SwiftParser *p, int line) {
    SwTransformScope *outer = p->transform;
    SwTransformScope scope = {.core = p->core, .cleanup = p->cleanup, .first = p->var_count,
                              .type = SW_TYPE_VOID, .done = cf_new_label(line)};
    int floor = p->break_floor;
    p->break_floor = p->break_depth;
    p->transform = &scope;
    sw_block_contents(p, 0, line);
    p->transform = outer;
    p->break_floor = floor;
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, scope.done);
}

/* Eager tasks own a shared record: cancellation flag, success tag, payload.
 * A later cancel marks the handle without replacing a completed result. */
SwVal sw_make_task(SwiftParser *p, int line) {
    int type = -1;
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<"))
        type = sw_async_handle_type(p, SW_T_TASK, line);
    sw_expect_sym(p, "{");
    SwVal result;
    SwLexer look = p->lex;
    if (!strcmp(look.t.text, "[")) sw_next(&look);
    if (p->in_actor_method && !strcmp(p->lex.t.text, "[") && !strcmp(look.t.text, "weak")) {
        /* The actor remains live for the entire eager operation. Keep
         * optional self syntax and route early returns to the task exit. */
        sw_expect_sym(p, "[");
        expect(p, "weak");
        expect(p, "self");
        sw_expect_sym(p, "]");
        expect(p, "in");
        int weak = p->weak_actor_self;
        p->weak_actor_self = 1;
        inline_void_body(p, line);
        p->weak_actor_self = weak;
        result = (SwVal){.type = sw_type_intern(p, SW_T_UNIT, 0, 0), .n = 1, .w = {sw_const(0)}};
    } else result = inline_result(p, 1, line);
    int throwing = p->types[result.type].kind == SW_T_EFFECT_RESULT;
    int inner = throwing ? p->types[result.type].inner : result.type;
    if (type < 0) type = sw_type_intern(p, SW_T_TASK, throwing, inner);
    if (inner != p->types[type].inner || (throwing && !p->types[type].ref))
        sw_die(line, "task body does not match declared result or failure type");
    int n = result.n - throwing;
    uint16_t base = sw_field_arena_alloc_words(p, sw_const(2 + n), line);
    store_word(base, 0, sw_const(0));
    store_word(base, 8, throwing ? result.w[0] : sw_const(1));
    for (int i = 0; i < n; i++) store_word(base, 16 + i * 8, result.w[i + throwing]);
    return (SwVal){.type = type, .n = 1, .w = {base}};
}

SwVal sw_task_member(SwiftParser *p, SwVal task, const char *name, int line) {
    uint16_t base = task.w[0];
    if (!strcmp(name, "cancel")) {
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
        store_word(base, 0, sw_const(1));
        return sw_void_value();
    }
    if (!strcmp(name, "isCancelled"))
        return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {load_word(base, 0)}};
    if (strcmp(name, "value")) sw_die(line, "unsupported Task member '%s'", name);
    SwType type = p->types[task.type];
    int n = sw_type_nvals(p, type.inner);
    if (n >= SW_MAX_WIRES) sw_die(line, "task result exceeds wire limit");
    int effects = SW_ASYNC | (type.ref ? SW_THROWS : 0);
    SwVal value = {.type = sw_type_intern(p, SW_T_EFFECT_RESULT, effects, type.inner), .n = n + 1};
    for (int i = 0; i <= n; i++) value.w[i] = load_word(base, 8 + i * 8);
    return sw_effect_result(p, value, p->try_mode, line);
}

/* Inline execution has one dynamic binding per key. Saved words belong
 * to the calling frame, so nested calls can rebind the same property. */
SwVal sw_task_value(SwiftParser *p, SwStaticLet *item, int bind, int line) {
    SwVal value = {0};
    if (bind) {
        /* Actor instances are discovered before body emission. Their
         * dispatchers can share immutable defaults, but have no per-task
         * storage for dynamic bindings yet. */
        if (sw_actor_total_instances(p))
            sw_die(line, "task-local bindings require inline execution without actor instances");
        sw_expect_sym(p, ".");
        expect(p, "withValue");
        sw_expect_sym(p, "(");
        value = sw_convert(p, sw_expr(p, 1), item->type, line);
        sw_expect_sym(p, ")");
        sw_expect_sym(p, "{");
    }
    uint16_t base = sw_glob_addr(item->offset);
    SwVal old = {.type = item->type, .n = sw_type_nvals(p, item->type)};
    for (int i = 0; i < old.n; i++) old.w[i] = load_word(base, i * 8);
    if (!bind) return old;
    for (int i = 0; i < old.n; i++) store_word(base, i * 8, value.w[i]);
    SwVal result = inline_result(p, 0, line);
    for (int i = 0; i < old.n; i++) store_word(base, i * 8, old.w[i]);
    if (result.type >= 0 && p->types[result.type].kind == SW_T_EFFECT_RESULT)
        return sw_effect_result(p, result, p->try_mode, line);
    result.lv_var = NULL;
    result.lv_mem = 0;
    return result;
}

static void require_wire(uint16_t condition, int line) {
    uint32_t ok = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, condition, WIRE_NONE, WIRE_NONE, ok);
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
}

static const CType ptr = {.base = TY_VOID, .ptr_depth = 1};
static const CType unit = {.base = TY_VOID};
static const CType integer = {.base = TY_I64};

/* Darwin block ABI with one captured word. The owner must keep the
 * referenced storage alive for the lifetime of any copied block. */
uint16_t sw_native_block(SwiftParser *p, unsigned *core, uint16_t context, int line) {
    if (!*core) {
        if (g_cf.core_count == MAX_CORES) sw_die(line, "too many completion handlers");
        *core = g_cf.core_count++;
    }
    static const char symbol[] = "_NSConcreteStackBlock";
    uint32_t name = cf_store_literal(symbol, sizeof(symbol));
    uint16_t lookup[] = {sw_const(-2), sw_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, name)};
    CType pointers[] = {ptr, ptr};
    uint16_t isa = sw_extern_call(p, "dlsym", ptr, lookup, 2, pointers, line);
    require_wire(isa, line);
    uint16_t zero = sw_const(0);
    static const uint64_t descriptor[] = {0, 40};
    uint32_t desc = cf_store_literal((const char *)descriptor, sizeof(descriptor));
    uint16_t block = sw_stack_buffer(p, 40);
    store_word(block, 0, isa);
    store_word(block, 8, zero); /* flags and reserved */
    store_word(block, 16, sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, *core));
    store_word(block, 24, sw_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, desc));
    store_word(block, 32, context);
    return block;
}

uint16_t sw_completion_block(SwiftParser *p, unsigned *core, uint16_t *context, int line) {
    uint16_t zero = sw_const(0);
    uint16_t sem = sw_extern_call(p, "dispatch_semaphore_create", ptr, &zero, 1, &integer, line);
    require_wire(sem, line);
    *context = sw_stack_buffer(p, core == &p->data_completion_core ? 32 : 24);
    store_word(*context, 0, sem);
    return sw_native_block(p, core, *context, line);
}

uint16_t sw_wait_completion(SwiftParser *p, uint16_t context, int line) {
    uint16_t sem = load_word(context, 0);
    uint16_t args[] = {sem, sw_const(-1)};
    CType params[] = {ptr, {.base = TY_U64}};
    sw_extern_call(p, "dispatch_semaphore_wait", integer, args, 2, params, line);
    sw_extern_call(p, "dispatch_release", unit, &sem, 1, &ptr, line);
    return load_word(context, 8);
}

static void emit_completion(SwiftParser *p, unsigned id, int object) {
    if (!id) return;
    IPCore *saved = p->core;
    IPCore *core = &g_cf.cores[id];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), "__swift_%s_completion", object == 2 ? "data" : object ? "object" : "authorization");
    core->is_static = core->is_defined = true;
    core->ret_type = unit;
    core->num_params = object == 2 ? 4 : object ? 2 : 3;
    core->param_offset = cf_reserve_param_types(core->num_params);
    for (int j = 0; j < core->num_params; j++) {
        g_cf.param_types[core->param_offset + j] = !object && j == 1 ? (CType){.base = TY_U8} : ptr;
        (void)sw_new_slot(core);
    }
    p->core = core;
    core->start_node = g_cf.node_count;
    uint16_t context = load_word(sw_read_slot(0), 32);
    uint16_t sem = load_word(context, 0);
    if (object) {
        /* The completion queue may drain its autorelease pool immediately. */
        for (int i = 1; i < core->num_params; i++) {
            uint16_t value = sw_read_slot(i);
            sw_objc_reference(p, value, 1);
            store_word(context, 8 * i, value);
        }
    } else {
        store_word(context, 8, sw_actor_norm(sw_read_slot(1), 1, true));
        store_word(context, 16, sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, sw_read_slot(2), WIRE_NONE, WIRE_NONE, 0));
    }
    sw_extern_call(p, "dispatch_semaphore_signal", integer, &sem, 1, &ptr, 0);
    sw_node(OP_RET, 0, 0, sw_const(0), WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
    sw_batch_boundary();
    p->core = saved;
}

static void emit_file_callback(SwiftParser *p, unsigned id, int directory) {
    if (!id) return;
    IPCore *saved = p->core;
    IPCore *core = &g_cf.cores[id];
    cf_reset_core(core);
    strcpy(core->name, directory ? "__swift_directory_error" : "__swift_readability");
    core->is_static = core->is_defined = true;
    core->ret_type = directory ? (CType){.base = TY_U8} : unit;
    int n = directory ? 3 : 2;
    core->num_params = n;
    core->param_offset = cf_reserve_param_types(n);
    for (int j = 0; j < n; j++) {
        g_cf.param_types[core->param_offset + j] = ptr;
        (void)sw_new_slot(core);
    }
    p->core = core;
    core->start_node = g_cf.node_count;
    uint16_t callback = load_word(sw_read_slot(0), 32);
    SwVal args = {.n = n - 1, .w = {sw_read_slot(1)}};
    if (directory) args.w[1] = sw_read_slot(2);
    int ret = directory ? SW_TYPE_BOOL : sw_type_intern(p, SW_T_UNIT, 0, 0);
    SwVal result = sw_call_callback_raw(p, callback, args, ret, 1, 1);
    sw_node(OP_RET, 0, 0, directory ? result.w[0] : WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
    sw_batch_boundary();
    p->core = saved;
}

/* Keep the argument packet alive until the main queue has consumed it.
 * A synchronous dispatch to our own main thread would deadlock. */
SwVal sw_main_callback(SwiftParser *p, uint16_t callback, SwVal args, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG) || args.n >= MAX_CALL_ARGS)
        sw_die(line, "main actor callback requires native macOS");
    unsigned *id = &p->main_thunks[args.n];
    if (!*id) {
        if (g_cf.core_count == MAX_CORES) sw_die(line, "too many main actor callbacks");
        *id = g_cf.core_count++;
    }
    uint16_t packet = args.n ? sw_stack_buffer(p, 8 * (1 + args.n)) : callback;
    if (args.n) store_word(packet, 0, callback);
    for (int j = 0; j < args.n; j++) store_word(packet, 8 * (1 + j), args.w[j]);
    uint32_t dispatch = cf_new_label(line), done = cf_new_label(line);
    uint16_t main = sw_extern_call(p, "pthread_main_np", (CType){.base = TY_I32}, NULL, 0, NULL, line);
    sw_node(OP_BRZ, 0, 0, main, WIRE_NONE, WIRE_NONE, dispatch);
    sw_call_raw(p, *id, &packet, 1, line);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, dispatch);
    static const char symbol[] = "_dispatch_main_q";
    uint32_t name = cf_store_literal(symbol, sizeof(symbol));
    uint16_t lookup[] = {sw_const(-2), sw_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, name)};
    CType params[] = {ptr, ptr, ptr};
    uint16_t queue = sw_extern_call(p, "dlsym", ptr, lookup, 2, params, line);
    require_wire(queue, line);
    uint16_t call[] = {queue, packet, sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, *id)};
    sw_extern_call(p, "dispatch_sync_f", unit, call, 3, params, line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return sw_void_value();
}

SwVal sw_dispatch_async(SwiftParser *p, SwVal queue, int line) {
    SwVal work = sw_work_item(p, line);
    unsigned *id = &p->main_thunks[0];
    if (!*id) {
        if (g_cf.core_count == MAX_CORES) sw_die(line, "too many dispatch callbacks");
        *id = g_cf.core_count++;
    }
    CType params[] = {ptr, ptr, ptr};
    uint16_t args[] = {queue.w[0], work.w[0], sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, *id)};
    sw_extern_call(p, "dispatch_async_f", unit, args, 3, params, line);
    return sw_void_value();
}

static void emit_main_callbacks(SwiftParser *p) {
    IPCore *saved = p->core;
    for (int n = -1; n < MAX_CALL_ARGS; n++) {
        unsigned id = n < 0 ? p->dispatch_handler : p->main_thunks[n];
        if (!id) continue;
        IPCore *core = &g_cf.cores[id];
        cf_reset_core(core);
        if (n < 0) strcpy(core->name, "__swift_dispatch_handler");
        else snprintf(core->name, sizeof(core->name), "__swift_main_callback_%d", n);
        core->is_static = core->is_defined = true;
        core->ret_type = unit;
        core->num_params = 1;
        core->param_offset = cf_reserve_param_types(1);
        g_cf.param_types[core->param_offset] = ptr;
        (void)sw_new_slot(core);
        p->core = core;
        core->start_node = g_cf.node_count;
        uint16_t packet = sw_read_slot(0);
        SwVal args = {.n = n < 0 ? 0 : n};
        for (int j = 0; j < n; j++) args.w[j] = load_word(packet, 8 * (1 + j));
        sw_call_callback_raw(p, n < 0 ? load_word(packet, 32) : n ? load_word(packet, 0) : packet, args, sw_type_intern(p, SW_T_UNIT, 0, 0), 0, 1);
        sw_node(OP_RET, 0, 0, sw_const(0), WIRE_NONE, WIRE_NONE, 0);
        core->end_node = g_cf.node_count;
        sw_batch_boundary();
    }
    p->core = saved;
}

void sw_emit_completion_callbacks(SwiftParser *p) {
    emit_main_callbacks(p);
    emit_file_callback(p, p->directory_error_core, 1);
    emit_file_callback(p, p->readability_core, 0);
    emit_completion(p, p->authorization_core, 0);
    emit_completion(p, p->object_completion_core, 1);
    emit_completion(p, p->data_completion_core, 2);
}

/* A clock-only child of a first-result group can be fused into a timed
 * wait. Keep the active deadline local to the executing native thread so
 * actor dispatch and the caller never cancel each other's waits. */
static uint16_t task_key(SwiftParser *p, int line) {
    if (!p->task_key_core) {
        if (g_cf.core_count == MAX_CORES) sw_die(line, "too many task support functions");
        p->task_key_core = g_cf.core_count++;
        p->task_key_offset = sw_global_alloc(p, "__swift_task_key", 16, 8, integer);
    }
    uint16_t once = sw_glob_addr(p->task_key_offset);
    uint16_t key = sw_node(OP_ADD, FLAG_PURE, 0, once, sw_const(8), WIRE_NONE, 0);
    uint16_t args[] = {once, key, sw_node(OP_CORE_ADDR, FLAG_PURE, 0,
                                         WIRE_NONE, WIRE_NONE, WIRE_NONE, p->task_key_core)};
    CType params[] = {ptr, ptr, ptr};
    sw_extern_call(p, "dispatch_once_f", unit, args, 3, params, line);
    return load_word(key, 0);
}

void sw_emit_task_key(SwiftParser *p) {
    if (!p->task_key_core) return;
    IPCore *saved = p->core;
    IPCore *core = &g_cf.cores[p->task_key_core];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), "__swift_init_task_key");
    core->is_static = core->is_defined = true;
    core->ret_type = unit;
    core->num_params = 1;
    core->param_offset = cf_reserve_param_types(1);
    g_cf.param_types[core->param_offset] = ptr;
    (void)sw_new_slot(core);
    p->core = core;
    core->start_node = g_cf.node_count;
    uint16_t args[] = {sw_read_slot(0), sw_const(0)};
    CType params[] = {ptr, ptr};
    uint16_t status = sw_extern_call(p, "pthread_key_create", (CType){.base = TY_I32}, args, 2, params, 0);
    require_wire(sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, status, WIRE_NONE, WIRE_NONE, 0), 0);
    sw_node(OP_RET, 0, 0, sw_const(0), WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
    sw_batch_boundary();
    p->core = saved;
}

static uint16_t current_deadline(SwiftParser *p, uint16_t key, int line) {
    return sw_extern_call(p, "pthread_getspecific", ptr, &key, 1, &integer, line);
}

static uint16_t deadline_or_forever(uint16_t deadline) {
    return sw_node(OP_MUX, FLAG_PURE, 0, deadline, sw_const(INT64_MAX), deadline, 0);
}

static void bind_deadline(SwiftParser *p, uint16_t key, uint16_t deadline, int line) {
    uint16_t args[] = {key, deadline};
    CType types[] = {integer, ptr};
    uint16_t status = sw_extern_call(p, "pthread_setspecific", (CType){.base = TY_I32}, args, 2, types, line);
    require_wire(sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, status, WIRE_NONE, WIRE_NONE, 0), line);
}

static uint16_t expired(SwiftParser *p, uint16_t deadline, int line) {
    return sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, sw_clock_now(p, line).w[0],
                   deadline, WIRE_NONE, 0);
}

/* Use the same deadline as continuation waits. A non-positive sleep
 * still observes cancellation but does not allocate a semaphore. */
static SwVal task_status(SwiftParser *p, uint16_t deadline, int sleep, int line) {
    uint16_t cancelled = expired(p, deadline, line);
    int flags = SW_THROWS | (sleep ? SW_ASYNC : 0);
    int type = sw_type_intern(p, SW_T_EFFECT_RESULT, flags, sw_type_intern(p, SW_T_UNIT, 0, 0));
    uint16_t ok = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(SW_CANCELLED), sw_const(1), cancelled, 0);
    SwVal status = {.type = type, .n = 2, .w = {ok, sw_const(0)}};
    return sw_effect_result(p, status, p->try_mode, line);
}

static void task_sleep(SwiftParser *p, uint16_t deadline, int until_instant, int line) {
    sw_expect_sym(p, "(");
    expect(p, until_instant ? "until" : "for");
    sw_expect_sym(p, ":");
    int type = sw_type_intern(p, until_instant ? SW_T_INSTANT : SW_T_DURATION, 0, 0);
    SwVal duration = sw_convert(p, sw_typed_expr(p, type), type, line);
    sw_expect_sym(p, ")");
    uint16_t now = sw_clock_now(p, line).w[0];
    if (until_instant) duration.w[0] = sw_node(OP_SUB, FLAG_PURE, 0, duration.w[0], now, WIRE_NONE, 0);
    uint16_t remaining = sw_node(OP_SUB, FLAG_PURE, 0, deadline, now, WIRE_NONE, 0);
    uint16_t shorter = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, duration.w[0], remaining, WIRE_NONE, 0);
    uint16_t delay = sw_node(OP_MUX, FLAG_PURE, 0, duration.w[0], remaining, shorter, 0);
    uint32_t done = cf_new_label(line);
    uint16_t positive = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, delay, sw_const(0), WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, positive, WIRE_NONE, WIRE_NONE, done);
    uint16_t zero = sw_const(0);
    uint16_t sem = sw_extern_call(p, "dispatch_semaphore_create", ptr, &zero, 1, &integer, line);
    require_wire(sem, line);
    CType time_types[] = {{.base = TY_U64}, integer};
    uint16_t args[] = {zero, delay};
    uint16_t until = sw_extern_call(p, "dispatch_time", time_types[0], args, 2, time_types, line);
    CType params[] = {ptr, time_types[0]};
    uint16_t timed[] = {sem, until};
    sw_extern_call(p, "dispatch_semaphore_wait", integer, timed, 2, params, line);
    sw_extern_call(p, "dispatch_release", unit, &sem, 1, &ptr, line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
}

SwVal sw_clock_sleep(SwiftParser *p, int line) {
    uint16_t deadline = deadline_or_forever(current_deadline(p, task_key(p, line), line));
    task_sleep(p, deadline, 1, line);
    return task_status(p, deadline, 1, line);
}

SwVal sw_current_task(SwiftParser *p, int line) {
    if (word(p, "detached")) {
        /* Eager execution has no priority scheduler. A detached operation
         * runs outside the caller's cancellation deadline. */
        if (sw_accept_sym(p, "(")) {
            expect(p, "priority");
            sw_expect_sym(p, ":");
            if (!word(p, "nil")) {
                sw_expect_sym(p, ".");
                if (!word(p, "high") && !word(p, "medium") && !word(p, "low") &&
                    !word(p, "userInitiated") && !word(p, "utility") && !word(p, "background"))
                    sw_die(line, "unknown task priority");
            }
            sw_expect_sym(p, ")");
        }
        uint16_t key = task_key(p, line);
        uint16_t saved = current_deadline(p, key, line);
        bind_deadline(p, key, sw_const(0), line);
        /* Task locals are dynamically rebound in shared storage. Restore
         * their declaration defaults while evaluating the detached body. */
        size_t count = 0;
        for (int i = 0; i < p->nstatic_lets; i++)
            if (p->static_lets[i].task_local)
                count += sw_type_nvals(p, p->static_lets[i].type);
        uint16_t *outer = count ? malloc(count * sizeof(*outer)) : NULL;
        if (count && !outer) sw_die(line, "cannot save task locals");
        size_t at = 0;
        for (int i = 0; i < p->nstatic_lets; i++) {
            SwStaticLet *item = &p->static_lets[i];
            if (!item->task_local) continue;
            uint16_t base = sw_glob_addr(item->offset);
            for (int j = 0; j < sw_type_nvals(p, item->type); j++) {
                outer[at++] = load_word(base, j * 8);
                store_word(base, j * 8, sw_const(j ? 0 : item->literal.value));
            }
        }
        SwVal task = sw_make_task(p, line);
        at = 0;
        for (int i = 0; i < p->nstatic_lets; i++) {
            SwStaticLet *item = &p->static_lets[i];
            if (!item->task_local) continue;
            uint16_t base = sw_glob_addr(item->offset);
            for (int j = 0; j < sw_type_nvals(p, item->type); j++)
                store_word(base, j * 8, outer[at++]);
        }
        free(outer);
        bind_deadline(p, key, saved, line);
        return task;
    }
    uint16_t deadline = deadline_or_forever(current_deadline(p, task_key(p, line), line));
    if (word(p, "isCancelled"))
        return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {expired(p, deadline, line)}};
    int sleep = word(p, "sleep");
    if (sleep) task_sleep(p, deadline, 0, line);
    else {
        expect(p, "checkCancellation");
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
    }
    return task_status(p, deadline, sleep, line);
}

static void group_member(SwiftParser *p, const char *group, const char *method) {
    expect(p, group);
    sw_expect_sym(p, ".");
    expect(p, method);
}

/* Value groups share the eager execution model of Task. Preserve each
 * completed child's status until next() consumes its result. */
SwVal sw_task_group_member(SwiftParser *p, SwVal group, const char *name, int line) {
    int elem = p->types[group.type].inner;
    int n = sw_type_nvals(p, elem);
    uint16_t base = group.w[0];
    if (!strcmp(name, "addTask")) {
        sw_expect_sym(p, "{");
        SwVal child = inline_result(p, 1, line);
        int throws = p->types[child.type].kind == SW_T_EFFECT_RESULT;
        if ((throws ? p->types[child.type].inner : child.type) != elem)
            sw_die(line, "task group element type mismatch");
        uint16_t node = sw_field_arena_alloc_words(p, sw_const(2 + n), line);
        store_word(node, 0, sw_const(0));
        store_word(node, 8, throws ? child.w[0] : sw_const(1));
        for (int i = 0; i < n; i++) store_word(node, 16 + 8*i, child.w[i + throws]);
        store_word(load_word(base, 8), 0, node);
        store_word(base, 8, node);
        return sw_void_value();
    }
    if (strcmp(name, "next")) sw_die(line, "unsupported task group member '%s'", name);
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    unsigned slots[SW_MAX_WIRES];
    for (int i = 0; i < n + 2; i++) {
        slots[i] = sw_new_slot(p->core);
        sw_write_slot(slots[i], sw_const(i == 0));
    }
    uint32_t done = cf_new_label(line);
    uint16_t node = load_word(base, 0);
    sw_node(OP_BRZ, 0, 0, node, WIRE_NONE, WIRE_NONE, done);
    sw_write_slot(slots[0], load_word(node, 8));
    sw_write_slot(slots[1], sw_const(1));
    for (int i = 0; i < n; i++) sw_write_slot(slots[i+2], load_word(node, 16 + 8*i));
    uint16_t next = load_word(node, 0);
    store_word(base, 0, next);
    sw_node(OP_BRNZ, 0, 0, next, WIRE_NONE, WIRE_NONE, done);
    store_word(base, 8, base);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    int optional = sw_type_intern(p, SW_T_OPTIONAL, 0, elem);
    SwVal result = {.type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS | SW_ASYNC, optional), .n = n + 2};
    for (int i = 0; i < result.n; i++) result.w[i] = sw_read_slot(slots[i]);
    return sw_effect_result(p, result, p->try_mode, line);
}

static SwVal value_group(SwiftParser *p, int line) {
    if (p->try_mode != 3) sw_die(line, "value task groups require plain try await");
    int elem = sw_parse_type(p);
    if (elem < 0 || sw_type_nvals(p, elem) > SW_MAX_WIRES - 2 || sw_managed_type(p, elem))
        sw_die(line, "unsupported task group element type");
    sw_expect_sym(p, ".");
    expect(p, "self");
    sw_expect_sym(p, ")");
    sw_expect_sym(p, "{");
    SwToken name = p->lex.t;
    if (name.kind != SW_ID) sw_die(line, "expected task group binding");
    sw_next(&p->lex);
    expect(p, "in");
    uint16_t base = sw_stack_buffer(p, 16);
    store_word(base, 0, sw_const(0));
    store_word(base, 8, base);
    int type = sw_type_intern(p, SW_T_TASK_GROUP, 0, elem);
    unsigned first = p->var_count;
    sw_add_local(p, name.text, type, (SwVal){.type = type, .n = 1, .w = {base}}, line);
    int mode = p->try_mode, awaiting = p->awaiting;
    p->try_mode = p->awaiting = 0;
    SwVal value = sw_transform_statements(p, SW_TYPE_INVALID, SW_TYPE_INVALID, 0, line);
    p->try_mode = mode;
    p->awaiting = awaiting;
    p->var_count = first;
    sw_expect_sym(p, "}");
    return value;
}

SwVal sw_deadline_group(SwiftParser *p, int line) {
    if (!p->awaiting || !p->try_mode || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "throwing task group requires native try await");
    sw_expect_sym(p, "(");
    expect(p, "of");
    sw_expect_sym(p, ":");
    if (!word(p, "Void")) return value_group(p, line);
    sw_expect_sym(p, ".");
    expect(p, "self");
    sw_expect_sym(p, ")");
    sw_expect_sym(p, "{");
    SwToken group = p->lex.t;
    if (group.kind != SW_ID) sw_die(line, "expected task group binding");
    sw_next(&p->lex);
    expect(p, "in");
    group_member(p, group.text, "addTask");
    SwLexer operation = p->lex;
    sw_skip_block(p);
    (void)sw_accept_sym(p, ";");
    group_member(p, group.text, "addTask");
    sw_expect_sym(p, "{");
    expect(p, "try");
    expect(p, "await");
    expect(p, "ContinuousClock");
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    sw_expect_sym(p, ".");
    expect(p, "sleep");
    sw_expect_sym(p, "(");
    expect(p, "until");
    sw_expect_sym(p, ":");
    SwVal target = sw_expr(p, 1);
    if (target.type < 0 || p->types[target.type].kind != SW_T_INSTANT)
        sw_die(line, "expected ContinuousClock.Instant deadline");
    sw_expect_sym(p, ")");
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
    expect(p, "defer");
    sw_expect_sym(p, "{");
    group_member(p, group.text, "cancelAll");
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
    expect(p, "_");
    sw_expect_sym(p, "=");
    expect(p, "try");
    expect(p, "await");
    group_member(p, group.text, "next");
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    (void)sw_accept_sym(p, ";");
    sw_expect_sym(p, "}");
    SwLexer after = p->lex;
    uint16_t key = task_key(p, line);
    uint16_t saved = current_deadline(p, key, line);
    uint16_t previous = deadline_or_forever(saved);
    uint16_t earlier = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, target.w[0], previous, WIRE_NONE, 0);
    uint16_t limit = sw_node(OP_MUX, FLAG_PURE, 0, target.w[0], previous, earlier, 0);
    limit = sw_node(OP_MUX, FLAG_PURE, 0, limit, sw_const(1), limit, 0);
    bind_deadline(p, key, limit, line);
    p->lex = operation;
    sw_expect_sym(p, "{");
    SwVal child = inline_result(p, 1, line);
    p->lex = after;
    int throws = p->types[child.type].kind == SW_T_EFFECT_RESULT;
    int result = throws ? p->types[child.type].inner : child.type;
    if (p->types[result].kind != SW_T_UNIT) sw_die(line, "expected Void task group operation");
    bind_deadline(p, key, saved, line);
    uint16_t timer = expired(p, target.w[0], line);
    uint16_t ok = throws ? sw_node(OP_MUX, FLAG_PURE, 0, sw_const(1), child.w[0], timer, 0) : sw_const(1);
    int type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS | SW_ASYNC, result);
    SwVal status = {.type = type, .n = 2, .w = {ok, sw_const(0)}};
    return sw_effect_result(p, status, p->try_mode, line);
}

SwVal sw_resume(SwiftParser *p, SwVal handle, int line) {
    SwType type = p->types[handle.type];
    int is_void = p->types[type.inner].kind == SW_T_UNIT;
    sw_expect_sym(p, "(");
    int failed = word(p, "throwing");
    SwVal value = {0};
    if (failed) {
        if (!type.ref) sw_die(line, "cannot throw through a Never continuation");
        sw_expect_sym(p, ":");
        expect(p, "CancellationError");
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
    } else if (!is_void || word(p, "returning")) {
        if (!is_void) expect(p, "returning");
        sw_expect_sym(p, ":");
        if (is_void) {
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
        } else {
            value = sw_convert(p, sw_expr(p, 1), type.inner, line);
            value = sw_copy_aggregate_field(p, value, type.inner, line);
        }
    }
    sw_expect_sym(p, ")");
    uint16_t base = handle.w[0];
    sw_extern_call(p, "os_unfair_lock_lock", unit, &base, 1, &ptr, line);
    uint16_t pending = sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0,
                               load_word(base, STATE), WIRE_NONE, WIRE_NONE, 0);
    require_wire(pending, line);
    for (int j = 0; j < value.n; j++) store_word(base, RESULT + 8*j, value.w[j]);
    store_word(base, STATE, sw_const(failed ? CANCELLED : RETURNED));
    uint16_t sem = load_word(base, SEMAPHORE);
    sw_extern_call(p, "os_unfair_lock_unlock", unit, &base, 1, &ptr, line);
    sw_extern_call(p, "dispatch_semaphore_signal", integer, &sem, 1, &ptr, line);
    return sw_void_value();
}

void sw_cancel(SwiftParser *p, int line) {
    sw_propagate(p, sw_const(SW_CANCELLED), line);
}

void sw_propagate(SwiftParser *p, uint16_t status, int line) {
    if (p->handler && p->task_failure == &p->handler->label) {
        sw_catch_jump(p, status, line);
        return;
    }
    if (p->in_locked_body || p->in_continuation)
        sw_die(line, "cannot throw out of a nonthrowing closure");
    if (p->task_failure) {
        if (*p->task_failure < 0) {
            *p->task_failure = (int)cf_new_label(line);
            p->task_status = sw_new_slot(p->core);
        }
        sw_write_slot(p->task_status, status);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, *p->task_failure);
        return;
    }
    if (p->in_top_level) {
        uint16_t code = sw_const(1);
        CType status = {.base = TY_I32};
        sw_extern_call(p, "exit", unit, &code, 1, &status, line);
        return;
    }
    if (p->cur_ret_type < 0) sw_die(line, "unhandled cancellation");
    SwType type = p->types[p->cur_ret_type];
    if (type.kind != SW_T_EFFECT_RESULT || !(type.ref & SW_THROWS))
        sw_die(line, "unhandled cancellation in a nonthrowing function");
    SwVal failed = {.type = p->cur_ret_type, .n = sw_type_nvals(p, p->cur_ret_type)};
    for (int i = 0; i < failed.n; i++) failed.w[i] = sw_const(0);
    failed.w[0] = status;
    sw_emit_return(p, 1, failed, line);
}

/* Both a continuation and an ordinary throwing call produce this layout. */
SwVal sw_effect_result(SwiftParser *p, SwVal value, int mode, int line) {
    if (value.type < 0) return value;
    SwType type = p->types[value.type];
    if (type.kind != SW_T_EFFECT_RESULT) return value;
    if ((type.ref & SW_ASYNC) && !p->awaiting) sw_die(line, "async call requires await");
    if (type.ref & SW_THROWS) {
        if (!mode) sw_die(line, "throwing call requires try");
        /* Only one is success. Other tags represent untyped failure,
         * cancellation, or a pointer to a nominal error record. */
        uint16_t status = value.w[0];
        value.w[0] = sw_effect_success(status);
        if (mode == 2) require_wire(value.w[0], line);
        if (mode == 3) {
            uint32_t success = cf_new_label(line);
            sw_node(OP_BRNZ, 0, 0, value.w[0], WIRE_NONE, WIRE_NONE, success);
            sw_propagate(p, status, line);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, success);
        }
        if (mode == 1 && !sw_is_optional(p, type.inner)) {
            value.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type.inner);
            value.try_payload = 1;
            return value;
        }
    }
    if (p->types[type.inner].kind == SW_T_UNIT) return sw_void_value();
    SwVal out = {.type = type.inner, .n = value.n - 1};
    for (int j = 0; j < out.n; j++) out.w[j] = value.w[j+1];
    return out;
}

/* mode: await, try?, try!, or propagating try. */
static uint16_t wait_deadline(SwiftParser *p, int line) {
    uint16_t deadline = current_deadline(p, task_key(p, line), line);
    uint16_t now = sw_clock_now(p, line).w[0];
    uint16_t delta = sw_node(OP_SUB, FLAG_PURE, 0, deadline, now, WIRE_NONE, 0);
    uint16_t future = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, deadline, now, WIRE_NONE, 0);
    uint16_t delay = sw_node(OP_MUX, FLAG_PURE, 0, delta, sw_const(0), future, 0);
    uint16_t time_args[] = {sw_const(0), delay};
    CType time_types[] = {{.base = TY_U64}, integer};
    uint16_t until = sw_extern_call(p, "dispatch_time", time_types[0], time_args, 2, time_types, line);
    return sw_node(OP_MUX, FLAG_PURE, 0, until, sw_const(-1), deadline, 0);
}

uint16_t sw_wait_data_task(SwiftParser *p, uint16_t context, uint16_t task, int line) {
    uint16_t sem = load_word(context, 0);
    uint16_t args[] = {sem, wait_deadline(p, line)};
    CType params[] = {ptr, {.base = TY_U64}};
    uint16_t timeout = sw_extern_call(p, "dispatch_semaphore_wait", integer, args, 2, params, line);
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, timeout, WIRE_NONE, WIRE_NONE, done);
    /* Cancellation still invokes the completion block. Join it before
     * returning so the block cannot outlive its stack packet. */
    sw_cancel_url_task(p, task);
    args[1] = sw_const(-1);
    sw_extern_call(p, "dispatch_semaphore_wait", integer, args, 2, params, line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    sw_extern_call(p, "dispatch_release", unit, &sem, 1, &ptr, line);
    return timeout;
}

static void emit_cancel_handler(SwiftParser *p) {
    int floor = p->break_floor;
    p->break_floor = p->break_depth;
    p->in_continuation++;
    sw_function_block(p, 0);
    p->in_continuation--;
    p->break_floor = floor;
}

/* Cooperative cancellation for an operation with explicit returns. Run
 * onCancel before an already-cancelled operation, or once at its exit
 * when a suspension observed the enclosing deadline. */
static SwVal cancellation_operation(SwiftParser *p, int mode, int line) {
    SwLexer body = p->lex;
    sw_skip_block(p);
    expect(p, "onCancel");
    sw_expect_sym(p, ":");
    SwLexer cancel = p->lex;
    uint16_t limit = deadline_or_forever(current_deadline(p, task_key(p, line), line));
    unsigned ran = sw_new_slot(p->core);
    sw_write_slot(ran, expired(p, limit, line));
    uint32_t start = cf_new_label(line), done = cf_new_label(line), join = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, sw_read_slot(ran), WIRE_NONE, WIRE_NONE, start);
    emit_cancel_handler(p);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, start);
    p->lex = body;
    sw_expect_sym(p, "{");
    SwCatch handler = {.label = cf_new_label(line), .first = p->var_count,
                       .status = sw_new_slot(p->core), .cleanup = p->cleanup};
    SwCatch *outer = p->handler;
    int *failure = p->task_failure;
    p->handler = &handler;
    p->task_failure = &handler.label;
    SwVal value = sw_transform_statements(p, SW_TYPE_INVALID, SW_TYPE_INVALID, 0, line);
    p->handler = outer;
    p->task_failure = failure;
    if (value.n >= SW_MAX_WIRES) sw_die(line, "operation result too wide");
    unsigned slots[SW_MAX_WIRES];
    for (int j = 0; j < value.n; j++) {
        slots[j] = sw_new_slot(p->core);
        sw_write_slot(slots[j], value.w[j]);
    }
    sw_write_slot(handler.status, sw_const(1));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, join);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, handler.label);
    for (int j = 0; j < value.n; j++) sw_write_slot(slots[j], sw_const(0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, join);
    sw_node(OP_BRNZ, 0, 0, sw_read_slot(ran), WIRE_NONE, WIRE_NONE, done);
    sw_node(OP_BRZ, 0, 0, expired(p, limit, line), WIRE_NONE, WIRE_NONE, done);
    p->lex = cancel;
    emit_cancel_handler(p);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    if (handler.reached && !mode) sw_die(line, "throwing operation requires try");
    SwVal result = {.type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, value.type),
                    .n = value.n + 1, .w = {sw_read_slot(handler.status)}};
    for (int j = 0; j < value.n; j++) result.w[j + 1] = sw_read_slot(slots[j]);
    return handler.reached ? sw_effect_result(p, result, mode, line) : value;
}

SwVal sw_with_continuation(SwiftParser *p, int mode, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "checked continuations require native macOS");
    int handler = word(p, "withTaskCancellationHandler");
    if (handler) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (!strcmp(look.t.text, "return")) sw_next(&look);
        if (!strcmp(look.t.text, "try")) sw_next(&look);
        if (strcmp(look.t.text, "await")) return cancellation_operation(p, mode, line);
        sw_expect_sym(p, "{");
        (void)word(p, "return");
        if (mode) expect(p, "try");
        expect(p, "await");
        SwVar *task = p->lex.t.kind == SW_ID ? sw_find_var(p, p->lex.t.text) : NULL;
        if (task && task->type >= 0 && p->types[task->type].kind == SW_T_TASK) {
            /* Eager tasks are complete when joined. A parent already
             * cancelled on entry runs the handler before reading value. */
            sw_next(&p->lex);
            sw_expect_sym(p, ".");
            expect(p, "value");
            sw_expect_sym(p, "}");
            expect(p, "onCancel");
            sw_expect_sym(p, ":");
            uint16_t deadline = deadline_or_forever(current_deadline(p, task_key(p, line), line));
            uint32_t done = cf_new_label(line);
            sw_node(OP_BRZ, 0, 0, expired(p, deadline, line), WIRE_NONE, WIRE_NONE, done);
            int floor = p->break_floor;
            p->break_floor = p->break_depth;
            p->in_continuation++;
            sw_function_block(p, 0);
            p->in_continuation--;
            p->break_floor = floor;
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
            p->try_mode = mode;
            p->awaiting++;
            SwVal result = sw_task_member(p, sw_read_var(p, task), "value", line);
            p->awaiting--;
            p->try_mode = 0;
            return result;
        }
    }
    expect(p, mode ? "withCheckedThrowingContinuation" : "withCheckedContinuation");
    sw_expect_sym(p, "{");
    int parens = sw_accept_sym(p, "(");
    if (p->lex.t.kind != SW_ID) sw_die(line, "expected continuation parameter");
    SwToken name = p->lex.t;
    sw_next(&p->lex);
    int id;
    if (parens && sw_accept_sym(p, ":")) id = sw_parse_type(p);
    else {
        int unit_type = sw_type_intern(p, SW_T_UNIT, 0, 0);
        id = sw_type_intern(p, SW_T_CONTINUATION, mode != 0, unit_type);
    }
    SwType type = p->types[id];
    if (type.kind != SW_T_CONTINUATION || type.ref != (mode != 0))
        sw_die(line, "continuation failure type does not match the registration");
    if (parens) sw_expect_sym(p, ")");
    expect(p, "in");

    int n = sw_type_nvals(p, type.inner);
    uint16_t base = sw_alloc_words(p, RESULT / 8 + n, "CheckedContinuation", line);
    uint16_t zero = sw_const(0);
    uint16_t sem = sw_extern_call(p, "dispatch_semaphore_create", ptr, &zero, 1, &integer, line);
    require_wire(sem, line);
    store_word(base, SEMAPHORE, sem);
    unsigned saved = p->var_count;
    int floor = p->break_floor;
    p->break_floor = p->break_depth;
    p->in_continuation++;
    sw_add_local(p, name.text, id, (SwVal){.type = id, .n = 1, .w = {base}}, line);
    while (!sw_accept_sym(p, "}")) {
        if (p->lex.t.kind == SW_EOF) sw_die(line, "unterminated continuation closure");
        sw_stmt(p);
    }
    sw_release_locals(p, saved, line);
    p->in_continuation--;
    p->break_floor = floor;
    p->var_count = saved;

    uint16_t args[] = {sem, sw_const(-1)};
    CType params[] = {ptr, {.base = TY_U64}};
    if (handler) {
        sw_expect_sym(p, "}");
        expect(p, "onCancel");
        sw_expect_sym(p, ":");
        sw_expect_sym(p, "{");
        uint16_t timed[] = {sem, wait_deadline(p, line)};
        uint16_t timeout = sw_extern_call(p, "dispatch_semaphore_wait", integer, timed, 2, params, line);
        uint32_t done = cf_new_label(line);
        sw_node(OP_BRZ, 0, 0, timeout, WIRE_NONE, WIRE_NONE, done);
        p->break_floor = p->break_depth;
        p->in_continuation++;
        while (!sw_accept_sym(p, "}")) {
            if (p->lex.t.kind == SW_EOF) sw_die(line, "unterminated cancellation handler");
            sw_stmt(p);
        }
        sw_release_locals(p, saved, line);
        p->in_continuation--;
        p->break_floor = floor;
        p->var_count = saved;
        /* A timeout doesn't consume the semaphore. Join the registration
         * even if a concurrent resume won the race with cancellation. */
        sw_extern_call(p, "dispatch_semaphore_wait", integer, args, 2, params, line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    } else
        sw_extern_call(p, "dispatch_semaphore_wait", integer, args, 2, params, line);
    sw_extern_call(p, "dispatch_release", unit, &sem, 1, &ptr, line);
    uint16_t ok = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, load_word(base, STATE),
                          sw_const(RETURNED), WIRE_NONE, 0);
    int result = sw_type_intern(p, SW_T_EFFECT_RESULT, mode ? SW_THROWS : 0, type.inner);
    if (mode) ok = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(1), sw_const(SW_CANCELLED), ok, 0);
    SwVal out = {.type = result, .n = n + 1, .w = {ok}};
    for (int j = 0; j < n; j++) out.w[j+1] = load_word(base, RESULT + 8*j);
    return sw_effect_result(p, out, mode, line);
}

/* A stream, its iterator and all continuation copies share a FIFO.
 * Only an empty open stream needs a semaphore. The reader owns that
 * semaphore until the producer detaches and signals it. */
enum { FINISHED = 8, WAITER = 16, HEAD = 24, TAIL = 32, WEAK_TASK = 40, STREAM_STATUS = 48, TERMINATION = 56 };

int sw_stream_type(SwiftParser *p, int throwing, int member, int line) {
    sw_expect_sym(p, "<");
    int elem = sw_parse_type(p);
    if (throwing) {
        sw_expect_sym(p, ",");
        (void)word(p, "any");
        expect(p, "Error");
    }
    sw_expect_sym(p, ">");
    SwTKind kind = SW_T_STREAM;
    if (member && sw_accept_sym(p, ".")) {
        if (word(p, "Iterator")) kind = SW_T_STREAM_ITERATOR;
        else if (word(p, "Continuation")) kind = SW_T_STREAM_WRITER;
        else sw_die(line, "expected stream Iterator or Continuation");
    }
    return sw_type_intern(p, kind, throwing, elem);
}

SwVal sw_make_stream(SwiftParser *p, int throwing, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "async streams require native macOS");
    int stream = !strcmp(p->lex.t.text, "<") ? sw_stream_type(p, throwing, 0, line) : p->expression_type;
    if (stream < 0 || p->types[stream].kind != SW_T_STREAM || p->types[stream].ref != throwing)
        sw_die(line, "cannot infer async stream element type");
    int elem = p->types[stream].inner;
    if (sw_type_nvals(p, elem) > SW_MAX_WIRES - 2)
        sw_die(line, "unsupported stream element type");
    int writer = sw_type_intern(p, SW_T_STREAM_WRITER, throwing, elem);
    int factory = sw_accept_sym(p, ".");
    if (factory) expect(p, "makeStream");
    if (factory || !strcmp(p->lex.t.text, "(")) {
        sw_expect_sym(p, "(");
        if (word(p, "bufferingPolicy")) {
            sw_expect_sym(p, ":");
            sw_expect_sym(p, ".");
            expect(p, "unbounded");
        }
        sw_expect_sym(p, ")");
    }
    uint16_t base = sw_alloc_words(p, 8, "AsyncStream", line);
    /* Tail points to the next empty link, initially the head itself. */
    store_word(base, TAIL, sw_node(OP_ADD, FLAG_PURE, 0, base, sw_const(HEAD), WIRE_NONE, 0));
    if (!factory) {
        sw_expect_sym(p, "{");
        SwToken name = p->lex.t;
        if (name.kind != SW_ID || p->var_count == SW_MAX_VARS) sw_die(line, "expected continuation binding");
        sw_next(&p->lex);
        expect(p, "in");
        sw_add_local(p, name.text, writer, (SwVal){.type = writer, .n = 1, .w = {base}}, line);
        inline_void_body(p, line);
        p->var_count--;
        return (SwVal){.type = stream, .n = 1, .w = {base}};
    }
    int types[] = {stream, writer};
    char labels[][48] = {"stream", "continuation"};
    int pair = sw_tuple_type(p, types, labels, 2, line);
    return (SwVal){.type = pair, .n = 2, .w = {base, base}};
}

/* The stream record is zero-filled, stable storage. Never call cancel
 * with the producer lock held: a delegate may finish the stream. */
static uint16_t stream_task_slot(uint16_t base) {
    return sw_node(OP_ADD, FLAG_PURE, 0, base, sw_const(WEAK_TASK), WIRE_NONE, 0);
}

static void stream_set_weak(SwiftParser *p, uint16_t base, uint16_t task, int line) {
    uint16_t args[] = {stream_task_slot(base), task};
    CType types[] = {ptr, ptr};
    sw_extern_call(p, "objc_storeWeak", ptr, args, 2, types, line);
}

static void stream_notify(SwiftParser *p, uint16_t callback, int cancelled, int line) {
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, callback, WIRE_NONE, WIRE_NONE, done);
    SwVal reason = {.type = SW_TYPE_BOOL, .n = 1, .w = {sw_const(cancelled)}};
    sw_call_callback(p, callback, reason, sw_type_intern(p, SW_T_UNIT, 0, 0), line, 1);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
}

void sw_stream_termination(SwiftParser *p, SwVal writer, int line) {
    uint16_t task = sw_const(0), callback = sw_const(0);
    SwLexer look = p->lex;
    if (!strcmp(look.t.text, "{")) sw_next(&look);
    if (!strcmp(look.t.text, "[")) {
        const char *capture[] = {"[", "weak", "self", "]"};
        for (int i = 0; i < 4 && !strcmp(look.t.text, capture[i]); i++) sw_next(&look);
    }
    int ignored = !strcmp(look.t.text, "_");
    if (ignored) {
        int type = sw_type_intern(p, SW_T_CALLBACK, SW_TYPE_BOOL + 1, sw_type_intern(p, SW_T_UNIT, 0, 0));
        callback = sw_closure_value(p, type, line).w[0];
    } else if (!word(p, "nil")) {
        sw_expect_sym(p, "{");
        if (sw_accept_sym(p, "@")) expect(p, "Sendable");
        sw_expect_sym(p, "[");
        expect(p, "weak");
        SwToken capture = p->lex.t;
        if (capture.kind != SW_ID) sw_die(line, "expected weak URL task capture");
        SwVar *var = sw_var(p, capture.text, line);
        if (var->type < 0 || (p->types[var->type].kind != SW_T_URL_DATA_TASK &&
                              p->types[var->type].kind != SW_T_URL_TASK))
            sw_die(line, "expected weak URL task capture");
        task = sw_read_var(p, var).w[0];
        sw_next(&p->lex);
        sw_expect_sym(p, "]");
        SwToken reason = p->lex.t;
        if (reason.kind != SW_ID) sw_die(line, "expected termination parameter");
        sw_next(&p->lex);
        expect(p, "in");
        expect(p, "if");
        expect(p, "case");
        sw_expect_sym(p, ".");
        expect(p, "cancelled");
        sw_expect_sym(p, "=");
        expect(p, reason.text);
        sw_expect_sym(p, "{");
        expect(p, capture.text);
        sw_expect_sym(p, "?");
        sw_expect_sym(p, ".");
        expect(p, "cancel");
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
        sw_expect_sym(p, "}");
        sw_expect_sym(p, "}");
    }
    uint16_t base = writer.w[0];
    sw_extern_call(p, "os_unfair_lock_lock", unit, &base, 1, &ptr, line);
    uint16_t live = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(0), task, load_word(base, FINISHED), 0);
    stream_set_weak(p, base, live, line);
    store_word(base, TERMINATION, sw_node(OP_MUX, FLAG_PURE, 0, sw_const(0), callback, load_word(base, FINISHED), 0));
    sw_extern_call(p, "os_unfair_lock_unlock", unit, &base, 1, &ptr, line);
}

static SwVal stream_write(SwiftParser *p, SwVal v, const char *name, int line) {
    SwType type = p->types[v.type];
    int finish = !strcmp(name, "finish");
    if (!finish && strcmp(name, "yield")) sw_die(line, "unsupported stream continuation method");
    sw_expect_sym(p, "(");
    int failed = finish && word(p, "throwing");
    SwVal value = {0};
    uint16_t status = sw_const(RETURNED);
    if (failed) {
        if (!type.ref) sw_die(line, "cannot throw through AsyncStream");
        sw_expect_sym(p, ":");
        if (word(p, "CancellationError")) {
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            status = sw_const(SW_CANCELLED);
        } else {
            SwVal error = sw_expr(p, 1);
            if (sw_is_optional(p, error.type)) {
                if (!sw_is_error(p, p->types[error.type].inner)) sw_die(line, "expected Error?");
                status = sw_node(OP_MUX, FLAG_PURE, 0, error.w[2], status, error.w[0], 0);
            } else if (error.type != SW_TYPE_NIL) status = sw_error_status(p, error, line);
        }
    } else if (!finish) {
        value = sw_convert(p, sw_typed_expr(p, type.inner), type.inner, line);
    }
    sw_expect_sym(p, ")");
    uint16_t base = v.w[0];
    unsigned notification = 0;
    if (finish) {
        notification = sw_new_slot(p->core);
        sw_write_slot(notification, sw_const(0));
    }
    uint32_t unlock = cf_new_label(line);
    sw_extern_call(p, "os_unfair_lock_lock", unit, &base, 1, &ptr, line);
    sw_node(OP_BRNZ, 0, 0, load_word(base, FINISHED), WIRE_NONE, WIRE_NONE, unlock);
    if (finish) {
        sw_write_slot(notification, load_word(base, TERMINATION));
        store_word(base, TERMINATION, sw_const(0));
        store_word(base, STREAM_STATUS, status);
        store_word(base, FINISHED, sw_const(1));
        stream_set_weak(p, base, sw_const(0), line);
    } else {
        value = sw_copy_aggregate_field(p, value, type.inner, line);
        sw_retain_value(p, value, line);
        uint16_t node = sw_field_arena_alloc_words(p, sw_const(value.n + 1), line);
        store_word(node, 0, sw_const(0));
        for (int i = 0; i < value.n; i++) store_word(node, 8 + i * 8, value.w[i]);
        store_word(load_word(base, TAIL), 0, node);
        store_word(base, TAIL, node);
    }
    uint16_t sem = load_word(base, WAITER);
    sw_node(OP_BRZ, 0, 0, sem, WIRE_NONE, WIRE_NONE, unlock);
    store_word(base, WAITER, sw_const(0));
    sw_extern_call(p, "dispatch_semaphore_signal", integer, &sem, 1, &ptr, line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, unlock);
    sw_extern_call(p, "os_unfair_lock_unlock", unit, &base, 1, &ptr, line);
    if (finish) stream_notify(p, sw_read_slot(notification), 0, line);
    return sw_void_value();
}

SwVal sw_stream_member(SwiftParser *p, SwVal v, const char *name, int line) {
    SwType type = p->types[v.type];
    if (type.kind == SW_T_STREAM_WRITER) return stream_write(p, v, name, line);
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    if (type.kind == SW_T_STREAM) {
        if (strcmp(name, "makeAsyncIterator")) sw_die(line, "expected makeAsyncIterator");
        int it = sw_type_intern(p, SW_T_STREAM_ITERATOR, type.ref, type.inner);
        return (SwVal){.type = it, .n = 1, .w = {v.w[0]}};
    }
    if (strcmp(name, "next")) sw_die(line, "expected next");
    if (!v.lv_mem && (!v.lv_var || (!v.lv_var->is_var &&
        !(p->in_mutating_method && !strcmp(v.lv_var->name, "self")))))
        sw_die(line, "next requires a mutable iterator");
    return sw_stream_next(p, v, line);
}

SwVal sw_stream_next(SwiftParser *p, SwVal v, int line) {
    SwType type = p->types[v.type];
    int n = sw_type_nvals(p, type.inner);
    if (n > SW_MAX_WIRES - 2) sw_die(line, "stream element is too wide");
    unsigned slots[SW_MAX_WIRES];
    for (int i = 0; i < n + 2; i++) {
        slots[i] = sw_new_slot(p->core);
        sw_write_slot(slots[i], sw_const(i == 0));
    }
    uint16_t base = v.w[0];
    uint32_t retry = cf_new_label(line), take = cf_new_label(line);
    uint32_t end = cf_new_label(line), unlock = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, retry);
    sw_extern_call(p, "os_unfair_lock_lock", unit, &base, 1, &ptr, line);
    uint16_t head = load_word(base, HEAD);
    sw_node(OP_BRNZ, 0, 0, head, WIRE_NONE, WIRE_NONE, take);
    uint16_t status = load_word(base, FINISHED);
    sw_node(OP_BRNZ, 0, 0, status, WIRE_NONE, WIRE_NONE, end);
    require_wire(sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, load_word(base, WAITER),
                         WIRE_NONE, WIRE_NONE, 0), line);
    uint16_t zero = sw_const(0);
    uint16_t sem = sw_extern_call(p, "dispatch_semaphore_create", ptr, &zero, 1, &integer, line);
    require_wire(sem, line);
    store_word(base, WAITER, sem);
    sw_extern_call(p, "os_unfair_lock_unlock", unit, &base, 1, &ptr, line);
    uint16_t args[] = {sem, wait_deadline(p, line)};
    CType params[] = {ptr, {.base = TY_U64}};
    uint16_t timeout = sw_extern_call(p, "dispatch_semaphore_wait", integer, args, 2, params, line);
    uint32_t release = cf_new_label(line), lost = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, timeout, WIRE_NONE, WIRE_NONE, release);
    /* A producer may already have signalled while the wait timed out.
     * Only the owner of the installed waiter may terminate the stream. */
    sw_extern_call(p, "os_unfair_lock_lock", unit, &base, 1, &ptr, line);
    sw_node(OP_BRZ, 0, 0, sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, load_word(base, WAITER), sem, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, lost);
    store_word(base, WAITER, zero);
    store_word(base, STREAM_STATUS, sw_const(RETURNED));
    store_word(base, FINISHED, sw_const(1));
    uint16_t slot = stream_task_slot(base);
    uint16_t task = sw_extern_call(p, "objc_loadWeakRetained", ptr, &slot, 1, &ptr, line);
    uint16_t callback = load_word(base, TERMINATION);
    store_word(base, TERMINATION, zero);
    stream_set_weak(p, base, zero, line);
    sw_extern_call(p, "os_unfair_lock_unlock", unit, &base, 1, &ptr, line);
    stream_notify(p, callback, 1, line);
    sw_cancel_url_task(p, task);
    sw_objc_reference(p, task, 0);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, release);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, lost);
    sw_extern_call(p, "os_unfair_lock_unlock", unit, &base, 1, &ptr, line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, release);
    sw_extern_call(p, "dispatch_release", unit, &sem, 1, &ptr, line);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, retry);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, take);
    sw_write_slot(slots[1], sw_const(1));
    for (int i = 0; i < n; i++) sw_write_slot(slots[2+i], load_word(head, 8 + i*8));
    uint16_t next = load_word(head, 0);
    store_word(base, HEAD, next);
    sw_node(OP_BRNZ, 0, 0, next, WIRE_NONE, WIRE_NONE, unlock);
    store_word(base, TAIL, sw_node(OP_ADD, FLAG_PURE, 0, base, sw_const(HEAD), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, unlock);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end);
    /* A terminal error is delivered once, after all buffered elements. */
    sw_write_slot(slots[0], load_word(base, STREAM_STATUS));
    store_word(base, STREAM_STATUS, sw_const(RETURNED));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, unlock);
    sw_extern_call(p, "os_unfair_lock_unlock", unit, &base, 1, &ptr, line);
    int optional = sw_type_intern(p, SW_T_OPTIONAL, 0, type.inner);
    int effects = SW_ASYNC | (type.ref ? SW_THROWS : 0);
    SwVal out = {.type = sw_type_intern(p, SW_T_EFFECT_RESULT, effects, optional), .n = n + 2};
    for (int i = 0; i < out.n; i++) out.w[i] = sw_read_slot(slots[i]);
    /* The dequeued item transfers the queue's retain to this expression. */
    sw_owned_result(p, out, line);
    return sw_effect_result(p, out, p->try_mode, line);
}
