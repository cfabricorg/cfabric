/* A wire is a 16-bit index. Save complete function bodies at boundaries,
 * retaining the shared function, extern, literal and label namespaces. */
typedef struct {
    Node *nodes;
    uint32_t count;
    uint32_t label_count;
    bool reset_labels;
} CfNativeBatch;

static CfNativeBatch batches[MAX_CORES];
static const Node *body_nodes[MAX_CORES];
static uint32_t batch_count, next_batch;
static size_t debug_offset;
static uint32_t batch_start[MAX_CORES], batch_end[MAX_CORES];

void cf_native_batches_reset(void) {
    for (uint32_t i = 0; i < batch_count; i++) free(batches[i].nodes);
    batch_count = next_batch = 0;
    memset(body_nodes, 0, sizeof(body_nodes));
}

void cf_native_batch_save(uint32_t threshold) {
    if (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) return;
    if (!g_cf.node_count) return;
    bool label_pressure = (threshold > 0 && g_cf.target_arch == ARCH_X64 &&
                           !g_cf.asmsec_chunk_count &&
                           g_cf.label_count >= STATIC_LABELS / 2);
    if (g_cf.node_count < threshold && !label_pressure) return;
    if (batch_count == MAX_CORES) cf_die(0, "too many native function batches");
    Node *nodes = malloc(g_cf.node_count * sizeof(*nodes));
    if (!nodes) cf_die(0, "cannot save function bodies");
    memcpy(nodes, g_cf.nodes, g_cf.node_count * sizeof(*nodes));
    if (CF_DEBUG) {
        if (!batch_count) debug_offset = 0;
        cf_debug_save(debug_offset);
        debug_offset += g_cf.node_count;
    }
    bool can_reset_labels = (g_cf.target_arch == ARCH_X64 && !g_cf.asmsec_chunk_count);
    if (can_reset_labels) {
        for (uint32_t i = 0; i < g_cf.node_count; i++) {
            if (nodes[i].op == OP_LABEL_ADDR) {
                can_reset_labels = false;
                break;
            }
        }
    }
    batches[batch_count++] = (CfNativeBatch){
        nodes, g_cf.node_count, g_cf.label_count, can_reset_labels
    };
    for (uint32_t id = 0; id < g_cf.core_count; id++) {
        const IPCore *core = &g_cf.cores[id];
        if (body_nodes[id] || core->start_node >= core->end_node) continue;
        body_nodes[id] = nodes;
        batch_start[id] = core->start_node;
        batch_end[id] = core->end_node;
    }
    g_cf.node_count = 0;
    if (can_reset_labels) g_cf.label_count = 0;
}

static bool load_batch(void *context) {
    (void)context;
    if (next_batch == batch_count) return false;
    const CfNativeBatch *batch = &batches[next_batch++];
    g_cf.partial_object_ir = batch_count > 1;
    g_cf.node_count = batch->count;
    if (batch->reset_labels) g_cf.label_count = batch->label_count;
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

void cf_native_batches_emit(int64_t start, int64_t parsed) {
    if (!batch_count) {
        cf_codegen(start, parsed, cf_now_ns());
        return;
    }
    cf_native_batch_save(0);
    cf_function_gc_prepare_batches(false, body_nodes);
    if (!cf_function_gc_discovering()) {
        /* Relocations span all batches, unlike the per-batch wire table. */
        bool growth = g_cf.allow_buffer_growth;
        g_cf.allow_buffer_growth = true;
        cf_codegen_object_batches(start, parsed, cf_now_ns(), load_batch, NULL);
        g_cf.allow_buffer_growth = growth;
    }
    cf_native_batches_reset();
}
