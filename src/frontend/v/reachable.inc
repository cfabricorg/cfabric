typedef struct {
    uint16_t ids[MAX_CORES];
    bool scheduled[MAX_CORES];
    uint32_t count;
} VBodyQueue;

static void queue_body(VBodyQueue *queue, uint32_t id) {
    if (id >= g_cf.core_count || queue->scheduled[id] || !functions[id].body.token.kind) return;
    queue->scheduled[id] = true;
    queue->ids[queue->count++] = (uint16_t)id;
}

static void queue_called_bodies(VBodyQueue *queue, const IPCore *core) {
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *node = &g_cf.nodes[i];
        if (node->op == OP_CORE_CALL || node->op == OP_CORE_TAIL ||
            (node->op == OP_CORE_ADDR && !node->aux))
            queue_body(queue, (uint32_t)node->imm);
    }
}

static void lower_reachable_bodies(VParser *p, uint32_t definitions) {
    VBodyQueue queue = {0};
    for (uint32_t id = 0; id < definitions; id++) {
        const VFunction *function = &functions[id];
        const IPCore *core = &g_cf.cores[id];
        bool initializer = !function->receiver && !function->owner.len &&
                           cf_str_eq(function->name, CF_STR_LIT("init"));
        if (p->program->files[function->file].module == 0 || !core->is_static ||
            function->markused || initializer || cf_function_gc_is_explicit_root(core->name))
            queue_body(&queue, id);
    }
    for (size_t i = 0; i < constants.count; i++) {
        const VConstant *value = &constants.data[i];
        if (!runtime_constant(value)) continue;
        lower_constant_getter(p, value);
        queue_called_bodies(&queue, &g_cf.cores[value->getter]);
        save_native_batch(p, false);
    }
    if (p->startup_core >= 0) {
        for (size_t i = 0; i < globals.count; i++) {
            const VGlobal *global = &globals.data[i];
            if (global_initializer_body(global)) {
                lower_global_initializer(p, global);
                queue_called_bodies(&queue, &g_cf.cores[global->initializer_id]);
                save_native_batch(p, false);
            } else if (global->initializer.kind) {
                queue_body(&queue, global->initializer_id);
            }
        }
    }
    size_t workers = 0, helpers = 0, adapters = 0;
    for (uint32_t i = 0;; i++) {
        while (i == queue.count) {
            if (helpers < record_helpers.count)
                lower_record_helper(p, record_helpers.data[helpers++]);
            else if (p->interface_equal_core >= 0 && !g_cf.cores[p->interface_equal_core].is_defined)
                lower_interface_equality(p);
            else if (p->string_alloc_core >= 0 && !g_cf.cores[p->string_alloc_core].is_defined)
                lower_string_helper(p, p->string_alloc_core);
            else if (p->literal_size_core >= 0 && !g_cf.cores[p->literal_size_core].is_defined)
                lower_string_helper(p, p->literal_size_core);
            else if (adapters < callbacks.count) {
                const VCallback *signature = &callbacks.data[adapters++];
                if (!signature->adapter) continue;
                lower_method_adapter(p, signature);
            } else return;
            queue_called_bodies(&queue, p->core);
            save_native_batch(p, false);
        }
        uint16_t id = queue.ids[i];
        lower_function(p, id);
        queue_called_bodies(&queue, &g_cf.cores[id]);
        save_native_batch(p, false);
        while (workers < spawn_entries.count) {
            VSpawnEntry worker = spawn_entries.data[workers++];
            lower_spawn_entry(p, worker);
            queue_called_bodies(&queue, &g_cf.cores[worker.thunk]);
            save_native_batch(p, false);
        }
    }
}
