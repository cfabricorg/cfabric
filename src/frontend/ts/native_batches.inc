/* A wire is a 16-bit index. Save complete function bodies at boundaries,
 * retaining the shared function, extern, literal and label namespaces. */
typedef struct {
    Node *nodes;
    uint32_t count;
} TsBatch;

static TsBatch batches[MAX_CORES];
static const Node *body_nodes[MAX_CORES];
static uint32_t batch_count, next_batch;
static size_t debug_offset;
static uint32_t batch_start[MAX_CORES], batch_end[MAX_CORES];

static void reset_batches(void) {
    for (uint32_t i = 0; i < batch_count; i++) free(batches[i].nodes);
    batch_count = next_batch = 0;
    memset(body_nodes, 0, sizeof(body_nodes));
}

static void save_batch(bool final) {
    if (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) return;
    if (!g_cf.node_count || (!final && g_cf.node_count < MAX_NODES / 3)) return;
    Node *nodes = malloc(g_cf.node_count * sizeof(*nodes));
    if (!nodes) ts_die(0, "cannot save function bodies");
    memcpy(nodes, g_cf.nodes, g_cf.node_count * sizeof(*nodes));
    if (CF_DEBUG) {
        if (!batch_count) debug_offset = 0;
        cf_debug_save(debug_offset);
        debug_offset += g_cf.node_count;
    }
    batches[batch_count++] = (TsBatch){nodes, g_cf.node_count};
    for (uint32_t id = 0; id < g_cf.core_count; id++) {
        const IPCore *core = &g_cf.cores[id];
        if (body_nodes[id] || core->start_node >= core->end_node) continue;
        body_nodes[id] = nodes;
        batch_start[id] = core->start_node;
        batch_end[id] = core->end_node;
    }
    g_cf.node_count = 0;
}

static bool load_batch(void *context) {
    (void)context;
    if (next_batch == batch_count) return false;
    const TsBatch *batch = &batches[next_batch++];
    g_cf.partial_object_ir = batch_count > 1;
    g_cf.node_count = batch->count;
    if (CF_DEBUG) {
        if (next_batch == 1) debug_offset = 0;
        cf_debug_load(debug_offset, 0, batch->count);
        debug_offset += batch->count;
    }
    memcpy(g_cf.nodes, batch->nodes, batch->count * sizeof(*g_cf.nodes));
    for (uint32_t id = 0; id < g_cf.core_count; id++) {
        bool active = body_nodes[id] == batch->nodes;
        g_cf.cores[id].start_node = active ? batch_start[id] : 0;
        g_cf.cores[id].end_node = active ? batch_end[id] : 0;
    }
    return true;
}

static void emit_program(int64_t start, int64_t parsed) {
    for (uint32_t id = 0; id < g_cf.core_count; id++) g_cf.cores[id].is_defined = true;
    if (!batch_count) {
        cf_codegen(start, parsed, cf_now_ns());
        return;
    }
    save_batch(true);
    cf_function_gc_prepare_batches(false, body_nodes);
    if (!cf_function_gc_discovering()) {
        /* Relocations span all batches, unlike the per-batch wire table. */
        bool growth = g_cf.allow_buffer_growth;
        g_cf.allow_buffer_growth = true;
        cf_codegen_object_batches(start, parsed, cf_now_ns(), load_batch, NULL);
        g_cf.allow_buffer_growth = growth;
    }
    reset_batches();
}
